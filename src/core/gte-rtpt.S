    .set push
    .set noreorder
    .set noat
    .text

    /* $8–$15 are the eight guest-register slots in generated JIT code.
     * Use physical register numbers because the EE ABI renames these. */

    /* HI and LO hold the two signed words of a 32-by-32 product. */
    .macro join_product result
    mfhi    $t9
    mflo    \result
    dsll32  $t9, $t9, 0
    dsll32  \result, \result, 0
    dsrl32  \result, \result, 0
    or      \result, \result, $t9
    .endm

    .macro join_product1 result
    mfhi1   $t9
    mflo1   \result
    dsll32  $t9, $t9, 0
    dsll32  \result, \result, 0
    dsrl32  \result, \result, 0
    or      \result, \result, $t9
    .endm

    .macro clamp result, input, lower, upper, flag
    pmaxw   \result, \input, \lower
    pminw   \result, \result, \upper
    sll     \result, \result, 0
    beq     \result, \input, 1f
    .if ((\flag) & 0xffff)
    ori     $t8, $zero, \flag
    .else
    lui     $t8, ((\flag) >> 16)
    .endif
    or      $a1, $a1, $t8
1:
    .endm

    .macro mac0_flags value
    sll     $at, \value, 0
    beq     $at, \value, 2f
    lui     $t8, 1
    bltz    \value, 1f
    nop
    b       2f
    or      $a1, $a1, $t8
1:
    ori     $a1, $a1, 0x8000
2:
    .endm

    /* The normalized depth is nonzero here. The lookup and both UNR
     * refinement steps use the same unsigned integer rounding as the GTE. */
    .macro project_divide depth
    lhu     $v0, 232($a0)
    sll     $t8, \depth, 1
    sltu    $at, $v0, $t8
    beq     $at, $zero, 1f
    lui     $11, 1
    plzcw   $at, \depth
    addiu   $at, $at, -15
    sllv    $v0, $v0, $at
    sllv    $v1, \depth, $at
    addiu   $at, $v1, -0x7fc0
    srl     $at, $at, 7
    addu    $at, $at, $a2
    lbu     $t8, 0($at)
    addiu   $t8, $t8, 0x101
    multu   $v1, $v1, $t8
    lui     $at, 0x0200
    ori     $at, $at, 0x80
    subu    $v1, $at, $v1
    srl     $v1, $v1, 8
    multu   $v1, $v1, $t8
    addiu   $v1, $v1, 0x80
    srl     $v1, $v1, 8
    multu   $v0, $v1
    join_product $v0
    ori     $at, $zero, 0x8000
    daddu   $v0, $v0, $at
    dsrl    $v0, $v0, 16
    ori     $11, $11, 0xffff
    sltu    $at, $v0, $11
    b       2f
    movn    $11, $v0, $at
1:
    lui     $at, 2
    or      $a1, $a1, $at
    ori     $11, $11, 0xffff
2:
    .endm

    .macro check_translation base, offset, target
    lw      $t8, \offset(\base)
    addu    $t8, $t8, $v0
    sltu    $at, $t8, $v1
    beq     $at, $zero, \target
    nop
    .endm

    /* ================================================================
     * jit_gte_rtpt_sf1 / jit_gte_rtps_sf1 — Exact dual-MAC RTPT & RTPS
     *
     * Inputs: a0 = &cpu.cp2_data[0], a1 = lm ? 0 : -32768.
     * In the checked translation range [-0x7ff00000, +0x7fefffff]:
     *   - Every 3-product partial sum fits the GTE's signed 44-bit MAC.
     *   - ((P + (tr << 12)) >> 12) == (P >> 12) + tr fits signed 32-bit.
     * Pipe 0 (mult/madd) and Pipe 1 (mult1/madd1) run rows 0 & 1 and
     * SX & SY projections in parallel.
     * ================================================================ */
    .balign 32
    .globl jit_gte_rtpt_sf1
    .ent jit_gte_rtpt_sf1
jit_gte_rtpt_sf1:
    addiu   $sp, $sp, -112
    sd      $8, 32($sp)
    sd      $9, 40($sp)
    sd      $10, 48($sp)
    sd      $11, 56($sp)
    sd      $12, 64($sp)
    sd      $13, 72($sp)
    sd      $14, 80($sp)
    sd      $15, 88($sp)
    lui     $v0, 0x7ff0
    lui     $v1, 0xffe0
    check_translation $a0, 148, .Lrtpt_fallback
    check_translation $a0, 152, .Lrtpt_fallback
    check_translation $a0, 156, .Lrtpt_fallback

    move    $12, $a1
    move    $a1, $zero
    ori     $13, $zero, 0x7fff
    lui     $a2, %hi(gte_unr_table)
    addiu   $a2, $a2, %lo(gte_unr_table)
    lw      $v0, 76($a0)            /* SZ0 = old SZ3 */
    sw      $v0, 64($a0)
    move    $14, $zero              /* loop offset: 0, 4, 8 */

.Lrtpt_vloop:
    sll     $at, $14, 1             /* vertex byte offset: 0, 8, 16 */
    addu    $at, $a0, $at
    lh      $v0, 0($at)             /* VX */
    lh      $v1, 2($at)             /* VY */
    lh      $a3, 4($at)             /* VZ */

.Lrtpt_vbody:
    /* Dual-MAC 3-row rotation + translation: Pipe 0 = Row 0 then Row 2, Pipe 1 = Row 1 */
    lh      $t8, 128($a0)           /* RT11 */
    lh      $t9, 134($a0)           /* RT21 */
    mult    $t8, $v0
    mult1   $t9, $v0
    lh      $t8, 130($a0)           /* RT12 */
    lh      $t9, 136($a0)           /* RT22 */
    madd    $t8, $v1
    madd1   $t9, $v1
    lh      $t8, 132($a0)           /* RT13 */
    lh      $t9, 138($a0)           /* RT23 */
    madd    $t8, $a3
    madd1   $t9, $a3

    lh      $t8, 140($a0)           /* RT31 */
    lw      $at, 148($a0)           /* TRX */
    mflo    $8
    mfhi    $t9
    mult    $t8, $v0                /* Pipe 0: Row 2 overlaps Pipe 1 drain */
    srl     $8, $8, 12
    sll     $t9, $t9, 20
    or      $8, $8, $t9
    addu    $8, $8, $at             /* $8 = MAC1 */

    lh      $t8, 142($a0)           /* RT32 */
    madd    $t8, $v1
    lw      $at, 152($a0)           /* TRY */
    mflo1   $9
    mfhi1   $t9
    lh      $t8, 144($a0)           /* RT33 */
    madd    $t8, $a3
    srl     $9, $9, 12
    sll     $t9, $t9, 20
    or      $9, $9, $t9
    addu    $9, $9, $at             /* $9 = MAC2 */

    lw      $at, 156($a0)           /* TRZ */
    mflo    $10
    mfhi    $t9
    srl     $10, $10, 12
    sll     $t9, $t9, 20
    or      $10, $10, $t9
    addu    $10, $10, $at           /* $10 = MAC3 */

    sw      $8, 100($a0)
    sw      $9, 104($a0)
    sw      $10, 108($a0)

    clamp   $15, $8, $12, $13, 0x01000000
    move    $8, $15
    clamp   $15, $9, $12, $13, 0x00800000
    move    $9, $15
    /* FLAG.22 always checks signed IR3 range [-32768..32767], even when LM=1. */
    addiu   $v0, $zero, -32768
    clamp   $15, $10, $v0, $13, 0x00400000
    sw      $8, 36($a0)
    sw      $9, 40($a0)
    pmaxw   $15, $15, $12
    sw      $15, 44($a0)

    ori     $v0, $zero, 0xffff
    clamp   $15, $10, $zero, $v0, 0x00040000
    addu    $at, $a0, $14
    sw      $15, 68($at)            /* SZ1 / SZ2 / SZ3 */

    project_divide $15

    /* Parallel SX (Pipe 0) and SY (Pipe 1) screen projection */
    mult    $11, $8
    mult1   $11, $9
    lui     $t8, %hi(gte_widescreen)
    lw      $t8, %lo(gte_widescreen)($t8)
    lw      $v0, 224($a0)           /* OFX */
    lw      $v1, 228($a0)           /* OFY */
    addiu   $a3, $zero, -1024
    ori     $10, $zero, 1023

    join_product $at
    beqz    $t8, .Lrtpt_sx_43
    nop
    dsll    $t9, $at, 1
    daddu   $at, $at, $t9
    dsra    $at, $at, 2
.Lrtpt_sx_43:
    daddu   $v0, $at, $v0
    mac0_flags $v0
    dsra    $v0, $v0, 16
    clamp   $8, $v0, $a3, $10, 0x4000

    join_product1 $at
    daddu   $v1, $at, $v1
    mac0_flags $v1
    dsra    $v1, $v1, 16
    clamp   $9, $v1, $a3, $10, 0x2000

    andi    $8, $8, 0xffff
    sll     $9, $9, 16
    or      $8, $8, $9
    addu    $at, $a0, $14
    addiu   $14, $14, 4
    sltiu   $t8, $14, 12
    bnez    $t8, .Lrtpt_vloop
    sw      $8, 48($at)             /* delay slot: store SXY0 / SXY1 / SXY2 */

    /* Final vertex depth cueing (MAC0 = DQA * q + DQB, IR0 = clamp(MAC0>>12, 0..0x1000)) */
    lh      $t8, 236($a0)
    mult    $t8, $11
    lw      $at, 240($a0)
    join_product $v0
    daddu   $v0, $v0, $at
    mac0_flags $v0
    sw      $v0, 96($a0)
    dsra    $v0, $v0, 12
    ori     $v1, $zero, 0x1000
    clamp   $15, $v0, $zero, $v1, 0x1000
    sw      $15, 32($a0)

    lui     $at, 0x7f87
    ori     $at, $at, 0xe000
    and     $at, $a1, $at
    lui     $v1, 0x8000
    movz    $v1, $zero, $at
    or      $a1, $a1, $v1
    b       .Lrtpt_restore
    sw      $a1, 252($a0)

.Lrtpt_fallback:
    sd      $ra, 96($sp)
    addiu   $a0, $a0, -0x148
    sltiu   $a2, $a1, 1
    jal     GTE_Inline_RTPT
    addiu   $a1, $zero, 1
    ld      $ra, 96($sp)
.Lrtpt_restore:
    ld      $8, 32($sp)
    ld      $9, 40($sp)
    ld      $10, 48($sp)
    ld      $11, 56($sp)
    ld      $12, 64($sp)
    ld      $13, 72($sp)
    ld      $14, 80($sp)
    ld      $15, 88($sp)
    jr      $ra
    addiu   $sp, $sp, 112
    .end jit_gte_rtpt_sf1

    .balign 32
    .globl jit_gte_rtps_sf1
    .ent jit_gte_rtps_sf1
jit_gte_rtps_sf1:
    addiu   $sp, $sp, -112
    sd      $8, 32($sp)
    sd      $9, 40($sp)
    sd      $10, 48($sp)
    sd      $11, 56($sp)
    sd      $12, 64($sp)
    sd      $13, 72($sp)
    sd      $14, 80($sp)
    sd      $15, 88($sp)
    lui     $v0, 0x7ff0
    lui     $v1, 0xffe0
    check_translation $a0, 148, .Lrtps_fallback
    check_translation $a0, 152, .Lrtps_fallback
    check_translation $a0, 156, .Lrtps_fallback

    move    $12, $a1
    move    $a1, $zero
    ori     $13, $zero, 0x7fff
    lui     $a2, %hi(gte_unr_table)
    addiu   $a2, $a2, %lo(gte_unr_table)

    /* Shift SZ and SXY FIFOs */
    lw      $v0, 68($a0)
    lw      $v1, 72($a0)
    lw      $t8, 76($a0)
    sw      $v0, 64($a0)
    sw      $v1, 68($a0)
    sw      $t8, 72($a0)
    lw      $v0, 52($a0)
    lw      $v1, 56($a0)
    sw      $v0, 48($a0)
    sw      $v1, 52($a0)

    /* Project V0 into SZ3 / SXY2 (offset 8 => single iteration of .Lrtpt_vbody) */
    lh      $v0, 0($a0)
    lh      $v1, 2($a0)
    lh      $a3, 4($a0)
    b       .Lrtpt_vbody
    addiu   $14, $zero, 8

.Lrtps_fallback:
    sd      $ra, 96($sp)
    addiu   $a0, $a0, -0x148
    sltiu   $a2, $a1, 1
    jal     GTE_Inline_RTPS
    addiu   $a1, $zero, 1
    ld      $ra, 96($sp)
    b       .Lrtpt_restore
    nop
    .end jit_gte_rtps_sf1

    /* ================================================================
     * jit_gte_avsz3 / jit_gte_avsz4 — Exact zero-stack AVSZ3 & AVSZ4
     *
     * Input: a0 = &cpu.cp2_data[0]. Clobbers ONLY a1-a3, v0-v1, HI/LO.
     * ================================================================ */
    .balign 16
    .globl jit_gte_avsz3
    .ent jit_gte_avsz3
jit_gte_avsz3:
    lhu     $v0, 68($a0)            /* SZ1 */
    lhu     $a1, 72($a0)            /* SZ2 */
    lhu     $a2, 76($a0)            /* SZ3 */
    lh      $v1, 244($a0)           /* (int16)ZSF3 */
    addu    $v0, $v0, $a1
    b       .Lavsz_common
    addu    $v0, $v0, $a2
    .end jit_gte_avsz3

    .balign 16
    .globl jit_gte_avsz4
    .ent jit_gte_avsz4
jit_gte_avsz4:
    lhu     $v0, 64($a0)            /* SZ0 */
    lhu     $a1, 68($a0)            /* SZ1 */
    lhu     $a2, 72($a0)            /* SZ2 */
    lhu     $a3, 76($a0)            /* SZ3 */
    lh      $v1, 248($a0)           /* (int16)ZSF4 */
    addu    $v0, $v0, $a1
    addu    $a2, $a2, $a3
    addu    $v0, $v0, $a2
.Lavsz_common:
    mult    $v1, $v0                /* exact 64-bit product (|P| <= 0x1_FFFE_0000) */
    move    $a3, $zero              /* FLAG */
    mflo    $a1
    mfhi    $a2
    sw      $a1, 96($a0)            /* MAC0 */
    sra     $v0, $a1, 31
    beq     $a2, $v0, 1f
    srl     $v0, $a1, 12            /* delay: low bits of (P >> 12) */
    bltz    $a2, 2f
    lui     $a3, 1                  /* bit 16: MAC0 positive overflow */
    b       1f
    nop
2:
    ori     $a3, $zero, 0x8000      /* bit 15: MAC0 negative overflow */
1:
    sll     $v1, $a2, 20
    or      $v0, $v0, $v1           /* $v0 = (int32_t)(P >> 12) */
    ori     $v1, $zero, 0xffff
    pmaxw   $a1, $v0, $zero
    pminw   $a1, $a1, $v1
    sll     $a1, $a1, 0
    sw      $a1, 28($a0)            /* OTZ */
    beq     $a1, $v0, 3f
    lui     $v1, 4                  /* bit 18: SZ3/OTZ saturation */
    or      $a3, $a3, $v1
3:
    lui     $v1, 0x8000
    movz    $v1, $zero, $a3         /* all three bits (18,16,15) trigger bit 31 */
    or      $a3, $a3, $v1
    jr      $ra
    sw      $a3, 252($a0)           /* FLAG */
    .end jit_gte_avsz4

    /* ================================================================
     * jit_gte_mvmva_sf1 — Exact zero-stack dual-MAC MVMVA (sf=1, mx<3, cv!=2)
     *
     * Inputs: a0 = &cpu.cp2_data[0],
     *         a1 = packed (1 | (lm<<1) | (mx<<2) | (v<<4) | (cv<<6))
     * Zero $8..$15 spills on the fast path; spills only on extreme translation.
     * ================================================================ */
    .balign 32
    .globl jit_gte_mvmva_sf1
    .ent jit_gte_mvmva_sf1
jit_gte_mvmva_sf1:
    /* Resolve translation pointer into $a3 (0 if cv == 3). */
    srl     $t8, $a1, 6
    andi    $t8, $t8, 3
    addiu   $t9, $t8, -3
    beqz    $t9, .Lmvmva_notr
    move    $a3, $zero
    sll     $t8, $t8, 5             /* cv * 32: 0=TR(148), 1=BK(180) */
    addu    $a3, $a0, $t8
    addiu   $a3, $a3, 148
    lui     $v0, 0x7ff0
    lui     $v1, 0xffe0
    check_translation $a3, 0, .Lmvmva_fallback
    check_translation $a3, 4, .Lmvmva_fallback
    check_translation $a3, 8, .Lmvmva_fallback
.Lmvmva_notr:
    /* Resolve matrix pointer into $a2 = $a0 + 128 + mx * 32. */
    srl     $t8, $a1, 2
    andi    $t8, $t8, 3
    sll     $t8, $t8, 5
    addu    $a2, $a0, $t8
    addiu   $a2, $a2, 128

    /* Load vector (vx=$v0, vy=$v1, vz=$at). v=0..2: packed 16b at 0/8/16; v=3: IR1..3 at 36/40/44. */
    srl     $t8, $a1, 4
    andi    $t8, $t8, 3
    addiu   $t9, $t8, -3
    beqz    $t9, .Lmvmva_vir
    sll     $t8, $t8, 3
    addu    $t8, $a0, $t8
    lh      $v0, 0($t8)
    lh      $v1, 2($t8)
    b       .Lmvmva_dot
    lh      $at, 4($t8)
.Lmvmva_vir:
    lh      $v0, 36($a0)
    lh      $v1, 40($a0)
    lh      $at, 44($a0)

.Lmvmva_dot:
    /* Dual-MAC 3-row matrix * vector (Pipe 0 = Row 0 then Row 2, Pipe 1 = Row 1) */
    lh      $t8, 0($a2)
    lh      $t9, 6($a2)
    mult    $t8, $v0
    mult1   $t9, $v0
    lh      $t8, 2($a2)
    lh      $t9, 8($a2)
    madd    $t8, $v1
    madd1   $t9, $v1
    lh      $t8, 4($a2)
    lh      $t9, 10($a2)
    madd    $t8, $at
    madd1   $t9, $at

    andi    $t8, $a1, 1
    beqz    $t8, .Lmvmva_drain_sf0
    nop

    /* Drain Row 0 BEFORE reusing Pipe 0 for Row 2 (sf=1: >> 12) */
    mflo    $t8
    mfhi    $t9
    srl     $t8, $t8, 12
    sll     $t9, $t9, 20
    or      $t9, $t8, $t9           /* $t9 = Row0 >> 12 */

    lh      $t8, 12($a2)
    mult    $t8, $v0                /* Pipe 0: Row 2 (v0 now free) */
    lh      $t8, 14($a2)
    madd    $t8, $v1                /* (v1 now free) */
    lh      $t8, 16($a2)
    madd    $t8, $at                /* (at & a2 now free) */

    /* Drain Row 1 from Pipe 1 into $v0 */
    mflo1   $v0
    mfhi1   $v1
    srl     $v0, $v0, 12
    sll     $v1, $v1, 20
    or      $v0, $v0, $v1           /* $v0 = Row1 >> 12 */

    /* Drain Row 2 from Pipe 0 into $v1 */
    mflo    $v1
    mfhi    $at
    srl     $v1, $v1, 12
    sll     $at, $at, 20
    or      $v1, $v1, $at           /* $v1 = Row2 >> 12 */

    beqz    $a3, .Lmvmva_store_mac
    nop
    lw      $t8, 0($a3)
    lw      $at, 4($a3)
    addu    $t9, $t9, $t8
    addu    $v0, $v0, $at
    lw      $t8, 8($a3)
    b       .Lmvmva_store_mac
    addu    $v1, $v1, $t8

.Lmvmva_drain_sf0:
    /* sf=0: no >> 12 shift; translation is shifted << 12. */
    mflo    $t9                     /* $t9 = (int32_t)Row0 */
    lh      $t8, 12($a2)
    mult    $t8, $v0                /* Pipe 0: Row 2 */
    lh      $t8, 14($a2)
    madd    $t8, $v1
    lh      $t8, 16($a2)
    madd    $t8, $at
    mflo1   $v0                     /* $v0 = (int32_t)Row1 */
    mflo    $v1                     /* $v1 = (int32_t)Row2 */
    beqz    $a3, .Lmvmva_store_mac
    nop
    lw      $t8, 0($a3)
    lw      $at, 4($a3)
    sll     $t8, $t8, 12
    sll     $at, $at, 12
    addu    $t9, $t9, $t8
    addu    $v0, $v0, $at
    lw      $t8, 8($a3)
    sll     $t8, $t8, 12
    addu    $v1, $v1, $t8

.Lmvmva_store_mac:
    sw      $t9, 100($a0)           /* MAC1 */
    sw      $v0, 104($a0)           /* MAC2 */
    sw      $v1, 108($a0)           /* MAC3 */

    andi    $at, $a1, 2             /* lm bit */
    addiu   $a2, $zero, -32768
    movn    $a2, $zero, $at         /* $a2 = lm ? 0 : -32768 */
    ori     $a3, $zero, 0x7fff      /* $a3 = 0x7fff */
    move    $a1, $zero              /* FLAG = 0 */

    clamp   $at, $t9, $a2, $a3, 0x01000000
    sw      $at, 36($a0)            /* IR1 */
    clamp   $at, $v0, $a2, $a3, 0x00800000
    sw      $at, 40($a0)            /* IR2 */
    clamp   $at, $v1, $a2, $a3, 0x00400000
    sw      $at, 44($a0)            /* IR3 */

    lui     $at, 0x0180             /* bits 24,23 set bit 31 summary; bit 22 does NOT */
    and     $at, $a1, $at
    lui     $t8, 0x8000
    movz    $t8, $zero, $at
    or      $a1, $a1, $t8
    jr      $ra
    sw      $a1, 252($a0)           /* FLAG */

.Lmvmva_fallback:
    addiu   $sp, $sp, -112
    sd      $8, 32($sp)
    sd      $9, 40($sp)
    sd      $10, 48($sp)
    sd      $11, 56($sp)
    sd      $12, 64($sp)
    sd      $13, 72($sp)
    sd      $14, 80($sp)
    sd      $15, 88($sp)
    sd      $ra, 96($sp)
    jal     GTE_Inline_MVMVA
    addiu   $a0, $a0, -0x148
    ld      $ra, 96($sp)
    b       .Lrtpt_restore
    nop
    .end jit_gte_mvmva_sf1
        /* ================================================================
     * jit_gte_gpf_sf1 — Exact zero-stack dual-MAC GPF (sf=1)
     *
     * Inputs: a0 = &cpu.cp2_data[0], a1 = lm ? 0 : -32768.
     * Clobbers ONLY a1-a3, v0-v1, t8-t9, at, HI/LO, HI1/LO1 (zero spills).
     * ================================================================ */
    .balign 32
    .globl jit_gte_gpf_sf1
    .ent jit_gte_gpf_sf1
jit_gte_gpf_sf1:
    lh      $a2, 32($a0)            /* IR0 */
    lh      $v0, 36($a0)            /* IR1 */
    lh      $v1, 40($a0)            /* IR2 */
    lh      $at, 44($a0)            /* IR3 */
    mult    $v0, $a2                /* Pipe 0: IR1 * IR0 (|P| <= 2^30) */
    mult1   $v1, $a2                /* Pipe 1: IR2 * IR0 */
    move    $a3, $a1                /* lm_min */
    move    $a1, $zero              /* FLAG = 0 */
    mflo    $v0
    mult    $at, $a2                /* Pipe 0: IR3 * IR0 */
    sra     $v0, $v0, 12            /* MAC1 */
    mflo1   $v1
    sra     $v1, $v1, 12            /* MAC2 */
    mflo    $at
    sra     $at, $at, 12            /* MAC3 */

.Lgpf_store:
    sw      $v0, 100($a0)
    sw      $v1, 104($a0)
    sw      $at, 108($a0)

    ori     $a2, $zero, 0x7fff
    clamp   $t9, $v0, $a3, $a2, 0x01000000
    sw      $t9, 36($a0)            /* IR1 */
    clamp   $t9, $v1, $a3, $a2, 0x00800000
    sw      $t9, 40($a0)            /* IR2 */
    clamp   $t9, $at, $a3, $a2, 0x00400000
    sw      $t9, 44($a0)            /* IR3 */

    /* Shift RGB FIFO */
    lw      $t8, 84($a0)
    lw      $t9, 88($a0)
    sw      $t8, 80($a0)
    sw      $t9, 84($a0)

    /* Pack RGB2 */
    sra     $v0, $v0, 4
    sra     $v1, $v1, 4
    sra     $at, $at, 4
    ori     $a2, $zero, 255
    clamp   $t9, $v0, $zero, $a2, 0x00200000
    clamp   $a3, $v1, $zero, $a2, 0x00100000
    sll     $a3, $a3, 8
    or      $t9, $t9, $a3
    clamp   $a3, $at, $zero, $a2, 0x00080000
    sll     $a3, $a3, 16
    or      $t9, $t9, $a3
    lbu     $a3, 27($a0)            /* CODE */
    sll     $a3, $a3, 24
    or      $t9, $t9, $a3
    sw      $t9, 88($a0)            /* RGB2 */

    lui     $at, 0x0180             /* bits 24,23 set bit 31 summary */
    and     $at, $a1, $at
    lui     $t8, 0x8000
    movz    $t8, $zero, $at
    or      $a1, $a1, $t8
    jr      $ra
    sw      $a1, 252($a0)           /* FLAG */
    .end jit_gte_gpf_sf1

    /* ================================================================
     * jit_gte_gpf_sf0 — Exact zero-stack dual-MAC GPF (sf=0)
     * Inputs: a0 = &cpu.cp2_data[0], a1 = lm ? 0 : -32768.
     * ================================================================ */
    .balign 32
    .globl jit_gte_gpf_sf0
    .ent jit_gte_gpf_sf0
jit_gte_gpf_sf0:
    lh      $a2, 32($a0)            /* IR0 */
    lh      $v0, 36($a0)            /* IR1 */
    lh      $v1, 40($a0)            /* IR2 */
    lh      $at, 44($a0)            /* IR3 */
    mult    $v0, $a2                /* Pipe 0: IR1 * IR0 (|P| <= 2^30) */
    mult1   $v1, $a2                /* Pipe 1: IR2 * IR0 */
    move    $a3, $a1                /* lm_min */
    move    $a1, $zero              /* FLAG = 0 */
    mflo    $v0                     /* MAC1 */
    mult    $at, $a2                /* Pipe 0: IR3 * IR0 */
    mflo1   $v1                     /* MAC2 */
    b       .Lgpf_store
    mflo    $at                     /* MAC3 */
    .end jit_gte_gpf_sf0

    /* ================================================================
     * jit_gte_sqr — Exact zero-stack dual-MAC SQR (sf=0 or 1, lm=0 or 1)
     * Inputs: a0 = &cpu.cp2_data[0], a1 = sf | (lm << 1).
     * ================================================================ */
    .balign 32
    .globl jit_gte_sqr
    .ent jit_gte_sqr
jit_gte_sqr:
    lh      $v0, 36($a0)            /* IR1 */
    lh      $v1, 40($a0)            /* IR2 */
    lh      $at, 44($a0)            /* IR3 */
    mult    $v0, $v0                /* Pipe 0: IR1^2 (<= 2^30) */
    mult1   $v1, $v1                /* Pipe 1: IR2^2 */
    andi    $t8, $a1, 1             /* sf */
    mflo    $t9                     /* m1 */
    mult    $at, $at                /* Pipe 0: IR3^2 */
    mflo1   $v0                     /* m2 */
    beqz    $t8, .Lmvmva_store_mac
    mflo    $v1                     /* m3 */
    sra     $t9, $t9, 12
    sra     $v0, $v0, 12
    b       .Lmvmva_store_mac
    sra     $v1, $v1, 12
    .end jit_gte_sqr

    /* ================================================================
     * jit_gte_op — Exact zero-stack dual-MAC OP (sf=0 or 1, lm=0 or 1)
     * Inputs: a0 = &cpu.cp2_data[0], a1 = sf | (lm << 1).
     * Cross product D x IR where D1=lo16(RT11RT12), D2=lo16(RT22RT23), D3=lo16(RT33).
     * |m_i| <= 2,147,450,880 < 2^31: exact in 32-bit signed LO, zero 44b overflow.
     * ================================================================ */
    .balign 32
    .globl jit_gte_op
    .ent jit_gte_op
jit_gte_op:
    lh      $v0, 36($a0)            /* IR1 */
    lh      $v1, 40($a0)            /* IR2 */
    lh      $a2, 44($a0)            /* IR3 */
    lh      $t8, 136($a0)           /* D2 = lo16(RT22RT23) */
    lh      $t9, 144($a0)           /* D3 = lo16(RT33) */
    mult    $a2, $t8                /* Pipe 0: IR3 * D2 */
    subu    $at, $zero, $v1         /* -IR2 (exact 32-bit even for -32768) */
    madd    $at, $t9                /* Pipe 0: IR3*D2 - IR2*D3 = m1 */
    lh      $a3, 128($a0)           /* D1 = lo16(RT11RT12) */
    mult1   $v0, $t9                /* Pipe 1: IR1 * D3 */
    subu    $at, $zero, $a2         /* -IR3 */
    madd1   $at, $a3                /* Pipe 1: IR1*D3 - IR3*D1 = m2 */
    mflo    $t9                     /* m1 */
    mult    $v1, $a3                /* Pipe 0: IR2 * D1 */
    subu    $at, $zero, $v0         /* -IR1 */
    madd    $at, $t8                /* Pipe 0: IR2*D1 - IR1*D2 = m3 */
    andi    $t8, $a1, 1             /* sf */
    mflo1   $v0                     /* m2 */
    beqz    $t8, .Lmvmva_store_mac
    mflo    $v1                     /* m3 */
    sra     $t9, $t9, 12
    sra     $v0, $v0, 12
    b       .Lmvmva_store_mac
    sra     $v1, $v1, 12
    .end jit_gte_op

    /* ================================================================
     * jit_gte_nc_sf1 — Unified exact dual-MAC NCS/NCT/NCCS/NCCT/NCDS/NCDT (sf=1)
     *
     * Inputs: a0 = &cpu.cp2_data[0],
     *         a1 = mode: bit0=lm, bit1=is_triple, bits2..3=kind (0=NC,1=NCC,2=NCD)
     * Spills only $8..$13 on the fast path; spills $14,$15,$ra only on fallback.
     * ================================================================ */
    .balign 32
    .globl jit_gte_nc_sf1
    .ent jit_gte_nc_sf1
jit_gte_nc_sf1:
    addiu   $sp, $sp, -64
    sd      $8, 0($sp)
    sd      $9, 8($sp)
    sd      $10, 16($sp)
    sd      $11, 24($sp)
    sd      $12, 32($sp)
    sd      $13, 40($sp)

    move    $12, $a1                /* save mode */
    lui     $v0, 0x7ff0
    lui     $v1, 0xffe0
    check_translation $a0, 180, .Lnc_fallback  /* RBK */
    check_translation $a0, 184, .Lnc_fallback  /* GBK */
    check_translation $a0, 188, .Lnc_fallback  /* BBK */

    srl     $t8, $12, 2             /* kind */
    addiu   $t9, $t8, -2
    bnez    $t9, .Lnc_checked
    nop
    check_translation $a0, 212, .Lnc_fallback  /* RFC */
    check_translation $a0, 216, .Lnc_fallback  /* GFC */
    check_translation $a0, 220, .Lnc_fallback  /* BFC */

.Lnc_checked:
    andi    $at, $12, 1             /* lm */
    addiu   $11, $zero, -32768
    movn    $11, $zero, $at         /* $11 = lm ? 0 : -32768 */

    andi    $at, $12, 2             /* is_triple */
    bnez    $at, .Lnc_start
    move    $a1, $zero              /* delay: FLAG = 0 */
    /* Single command: shift RGB FIFO once now; write result to RGB2 */
    lw      $v0, 84($a0)
    lw      $v1, 88($a0)
    sw      $v0, 80($a0)
    sw      $v1, 84($a0)

.Lnc_start:
    move    $13, $zero              /* loop_off: 0, 4, 8 */

.Lnc_loop:
    /* Step 1: L (160) * Vi (no translation) */
    sll     $at, $13, 1             /* vertex byte offset: 0, 8, 16 */
    addu    $at, $a0, $at
    lh      $v0, 0($at)             /* VX */
    lh      $v1, 2($at)             /* VY */
    lh      $a3, 4($at)             /* VZ */

    lh      $t8, 160($a0)           /* L11 */
    lh      $t9, 166($a0)           /* L21 */
    mult    $t8, $v0
    mult1   $t9, $v0
    lh      $t8, 162($a0)           /* L12 */
    lh      $t9, 168($a0)           /* L22 */
    madd    $t8, $v1
    madd1   $t9, $v1
    lh      $t8, 164($a0)           /* L13 */
    lh      $t9, 170($a0)           /* L23 */
    madd    $t8, $a3
    madd1   $t9, $a3

    lh      $t8, 172($a0)           /* L31 */
    mflo    $8
    mfhi    $t9
    mult    $t8, $v0                /* Pipe 0: Row 2 */
    srl     $8, $8, 12
    sll     $t9, $t9, 20
    or      $8, $8, $t9             /* MAC1(L) */

    lh      $t8, 174($a0)           /* L32 */
    madd    $t8, $v1
    mflo1   $9
    mfhi1   $t9
    lh      $t8, 176($a0)           /* L33 */
    madd    $t8, $a3
    srl     $9, $9, 12
    sll     $t9, $t9, 20
    or      $9, $9, $t9             /* MAC2(L) */

    mflo    $10
    mfhi    $t9
    srl     $10, $10, 12
    sll     $t9, $t9, 20
    or      $10, $10, $t9           /* MAC3(L) */

    ori     $a2, $zero, 0x7fff
    clamp   $v0, $8,  $11, $a2, 0x01000000
    clamp   $v1, $9,  $11, $a2, 0x00800000
    clamp   $a3, $10, $11, $a2, 0x00400000

    /* Step 2: BK (180) + LC (192) * IR ($v0,$v1,$a3) */
    lh      $t8, 192($a0)           /* LR1 */
    lh      $t9, 198($a0)           /* LG1 */
    mult    $t8, $v0
    mult1   $t9, $v0
    lh      $t8, 194($a0)           /* LR2 */
    lh      $t9, 200($a0)           /* LG2 */
    madd    $t8, $v1
    madd1   $t9, $v1
    lh      $t8, 196($a0)           /* LR3 */
    lh      $t9, 202($a0)           /* LG3 */
    madd    $t8, $a3
    madd1   $t9, $a3

    lh      $t8, 204($a0)           /* LB1 */
    lw      $at, 180($a0)           /* RBK */
    mflo    $8
    mfhi    $t9
    mult    $t8, $v0                /* Pipe 0: Row 2 */
    srl     $8, $8, 12
    sll     $t9, $t9, 20
    or      $8, $8, $t9
    addu    $8, $8, $at             /* MAC1(BK+LC*IR) */

    lh      $t8, 206($a0)           /* LB2 */
    madd    $t8, $v1
    lw      $at, 184($a0)           /* GBK */
    mflo1   $9
    mfhi1   $t9
    lh      $t8, 208($a0)           /* LB3 */
    madd    $t8, $a3
    srl     $9, $9, 12
    sll     $t9, $t9, 20
    or      $9, $9, $t9
    addu    $9, $9, $at             /* MAC2(BK+LC*IR) */

    lw      $at, 188($a0)           /* BBK */
    mflo    $10
    mfhi    $t9
    srl     $10, $10, 12
    sll     $t9, $t9, 20
    or      $10, $10, $t9
    addu    $10, $10, $at           /* MAC3(BK+LC*IR) */

    clamp   $v0, $8,  $11, $a2, 0x01000000
    clamp   $v1, $9,  $11, $a2, 0x00800000
    clamp   $a3, $10, $11, $a2, 0x00400000

    srl     $t8, $12, 2             /* kind: 0=NC, 1=NCC, 2=NCD */
    beqz    $t8, .Lnc_push_color
    nop

    /* Step 3: RGBC * IR << 4 (exact signed 32-bit, |m| <= 0x07F80000) */
    lbu     $t9, 24($a0)            /* R */
    lbu     $at, 25($a0)            /* G */
    mult    $v0, $t9                /* Pipe 0: R * IR1 */
    mult1   $v1, $at                /* Pipe 1: G * IR2 */
    lbu     $t9, 26($a0)            /* B */
    mflo    $8
    mult    $a3, $t9                /* Pipe 0: B * IR3 */
    sll     $8, $8, 4               /* acc1 */
    mflo1   $9
    sll     $9, $9, 4               /* acc2 */
    mflo    $10
    sll     $10, $10, 4             /* acc3 */

    addiu   $t9, $t8, -1
    bnez    $t9, .Lnc_depth_cue
    nop

    /* NCCS / NCCT: MAC = acc >> 12, IR = clamp(MAC, lm) */
    sra     $8, $8, 12
    sra     $9, $9, 12
    sra     $10, $10, 12
    clamp   $v0, $8,  $11, $a2, 0x01000000
    clamp   $v1, $9,  $11, $a2, 0x00800000
    clamp   $a3, $10, $11, $a2, 0x00400000
    b       .Lnc_push_color
    nop

.Lnc_depth_cue:
    /* NCDS / NCDT: interpolate_color_acc(acc1..3, sf=1, lm) */
    addiu   $at, $zero, -32768
    subu    $t9, $zero, $8
    sra     $t9, $t9, 12
    lw      $t8, 212($a0)           /* RFC */
    addu    $t9, $t9, $t8
    clamp   $v0, $t9, $at, $a2, 0x01000000  /* tmp_ir1 (lm=0) */

    subu    $t9, $zero, $9
    sra     $t9, $t9, 12
    lw      $t8, 216($a0)           /* GFC */
    addu    $t9, $t9, $t8
    clamp   $v1, $t9, $at, $a2, 0x00800000  /* tmp_ir2 (lm=0) */

    subu    $t9, $zero, $10
    sra     $t9, $t9, 12
    lw      $t8, 220($a0)           /* BFC */
    addu    $t9, $t9, $t8
    clamp   $a3, $t9, $at, $a2, 0x00400000  /* tmp_ir3 (lm=0) */

    lh      $at, 32($a0)            /* IR0 */
    mult    $v0, $at                /* Pipe 0: tmp_ir1 * IR0 */
    mult1   $v1, $at                /* Pipe 1: tmp_ir2 * IR0 */
    mflo    $t9
    mult    $a3, $at                /* Pipe 0: tmp_ir3 * IR0 */
    addu    $8, $8, $t9
    sra     $8, $8, 12              /* MAC1 */
    mflo1   $t9
    addu    $9, $9, $t9
    sra     $9, $9, 12              /* MAC2 */
    mflo    $t9
    addu    $10, $10, $t9
    sra     $10, $10, 12            /* MAC3 */

    clamp   $v0, $8,  $11, $a2, 0x01000000
    clamp   $v1, $9,  $11, $a2, 0x00800000
    clamp   $a3, $10, $11, $a2, 0x00400000

.Lnc_push_color:
    sw      $8,  100($a0)           /* MAC1 */
    sw      $9,  104($a0)           /* MAC2 */
    sw      $10, 108($a0)           /* MAC3 */
    sw      $v0, 36($a0)            /* IR1 */
    sw      $v1, 40($a0)            /* IR2 */
    sw      $a3, 44($a0)            /* IR3 */

    sra     $8, $8, 4
    sra     $9, $9, 4
    sra     $10, $10, 4
    ori     $a2, $zero, 255
    clamp   $v0, $8,  $zero, $a2, 0x00200000
    clamp   $v1, $9,  $zero, $a2, 0x00100000
    clamp   $a3, $10, $zero, $a2, 0x00080000
    lbu     $t9, 27($a0)            /* CODE */
    sll     $v1, $v1, 8
    sll     $a3, $a3, 16
    sll     $t9, $t9, 24
    or      $v0, $v0, $v1
    or      $a3, $a3, $t9
    or      $v0, $v0, $a3

    andi    $at, $12, 2             /* is_triple */
    beqz    $at, .Lnc_done_single
    addu    $t8, $a0, $13
    addiu   $13, $13, 4
    sltiu   $t9, $13, 12
    bnez    $t9, .Lnc_loop
    sw      $v0, 80($t8)            /* delay: store RGB0 / RGB1 / RGB2 */
    b       .Lnc_finish
    nop

.Lnc_done_single:
    sw      $v0, 88($a0)            /* RGB2 */

.Lnc_finish:
    lui     $at, 0x0180             /* bits 24,23 set bit 31 summary */
    and     $at, $a1, $at
    lui     $t8, 0x8000
    movz    $t8, $zero, $at
    or      $a1, $a1, $t8
    sw      $a1, 252($a0)           /* FLAG */

.Lnc_restore:
    ld      $8, 0($sp)
    ld      $9, 8($sp)
    ld      $10, 16($sp)
    ld      $11, 24($sp)
    ld      $12, 32($sp)
    ld      $13, 40($sp)
    jr      $ra
    addiu   $sp, $sp, 64

.Lnc_fallback:
    addiu   $sp, $sp, -64
    sd      $14, 32($sp)
    sd      $15, 40($sp)
    sd      $ra, 48($sp)
    srl     $t8, $12, 1
    sll     $t8, $t8, 2
    lui     $t9, %hi(.Lnc_fallback_table)
    addiu   $t9, $t9, %lo(.Lnc_fallback_table)
    addu    $t9, $t9, $t8
    lw      $t9, 0($t9)
    andi    $a2, $12, 1             /* lm */
    addiu   $a0, $a0, -0x148        /* &cpu */
    jalr    $t9
    addiu   $a1, $zero, 1           /* delay: sf = 1 */
    ld      $14, 32($sp)
    ld      $15, 40($sp)
    ld      $ra, 48($sp)
    b       .Lnc_restore
    addiu   $sp, $sp, 64
    .end jit_gte_nc_sf1

    .section .rodata
    .balign 4
.Lnc_fallback_table:
    .word   GTE_Inline_NCS
    .word   GTE_Inline_NCT
    .word   GTE_Inline_NCCS
    .word   GTE_Inline_NCCT
    .word   GTE_Inline_NCDS
    .word   GTE_Inline_NCDT
    .text
    .set pop
