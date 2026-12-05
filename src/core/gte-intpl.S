    .set push
    .set noreorder
    .set noat
    .text

    /* a0 points to CP2 data register 0. This leaf preserves the JIT's
     * pinned registers and all eight dynamic slots. a2 accumulates FLAG
     * and a3 holds the packed RGB result, including the original code. */
    .macro intpl_channel name, lane, sf, lm
    lh      $v0, (36 + 4 * \lane)($a0)  /* signed IR */
    lw      $v1, (212 + 4 * \lane)($a0) /* signed far color */
    dsubu   $v1, $v1, $v0
    /* The intermediate MAC is (far - IR) * 4096. A signed 32-bit
     * overflow in the difference therefore sets the 44-bit MAC flag. */
    sll     $at, $v1, 0
    bne     $at, $v1, \name\()_overflow\lane
    sll     $v0, $v0, 12
\name\()_interpolate\lane:
    .if !\sf
    sll     $at, $at, 12
    .endif
    /* IR clamps the narrowed MAC, including when the far-color
     * difference overflowed. lm only applies to the final clamp. */
    pmaxw   $v1, $at, $t8
    pminw   $v1, $v1, $t9
    sll     $v1, $v1, 0
    beq     $v1, $at, 1f
    mult    $v1, $v1, $a1
    lui     $at, ((0x0100 >> \lane) | (0x8000 * (1 - \lane / 2)))
    or      $a2, $a2, $at
1:
    /* |IR0 * difference + IR * 4096| fits in signed 32 bits. */
    addu    $v0, $v0, $v1
    .if \sf
    sra     $v0, $v0, 12
    .endif
    sw      $v0, (100 + 4 * \lane)($a0)
    .if \lm
    pmaxw   $v1, $v0, $zero
    .else
    pmaxw   $v1, $v0, $t8
    .endif
    pminw   $v1, $v1, $t9
    sll     $v1, $v1, 0
    sw      $v1, (36 + 4 * \lane)($a0)
    beq     $v1, $v0, 2f
    sra     $v0, $v0, 4
    lui     $at, ((0x0100 >> \lane) | (0x8000 * (1 - \lane / 2)))
    or      $a2, $a2, $at
2:
    ori     $at, $zero, 255
    pmaxw   $v1, $v0, $zero
    pminw   $v1, $v1, $at
    sll     $v1, $v1, 0
    beq     $v1, $v0, 3f
    sll     $v1, $v1, (8 * \lane)
    lui     $at, (0x0020 >> \lane)
    or      $a2, $a2, $at
3:
    or      $a3, $a3, $v1
    .endm

    .macro intpl_overflow name, lane
\name\()_overflow\lane:
    bltz    $v1, 1f
    lui     $v1, (0x8000 | (0x4000 >> \lane))
    b       \name\()_interpolate\lane
    or      $a2, $a2, $v1
1:
    lui     $v1, (0x8000 | (0x0800 >> \lane))
    b       \name\()_interpolate\lane
    or      $a2, $a2, $v1
    .endm

    .macro intpl name, sf, lm
    .balign 32
    .globl  \name
    .ent    \name
\name:
    lh      $a1, 32($a0)
    lw      $a3, 24($a0)
    lui     $at, 0xff00
    and     $a3, $a3, $at
    addu    $a2, $zero, $zero
    addiu   $t8, $zero, -32768
    ori     $t9, $zero, 32767
    intpl_channel \name, 0, \sf, \lm
    intpl_channel \name, 1, \sf, \lm
    intpl_channel \name, 2, \sf, \lm
    lw      $v0, 84($a0)
    lw      $v1, 88($a0)
    sw      $v0, 80($a0)
    sw      $v1, 84($a0)
    sw      $a3, 88($a0)
    jr      $ra
    sw      $a2, 252($a0)
    intpl_overflow \name, 0
    intpl_overflow \name, 1
    intpl_overflow \name, 2
    .end    \name
    .endm

    intpl jit_gte_intpl_00, 0, 0
    intpl jit_gte_intpl_01, 0, 1
    intpl jit_gte_intpl_10, 1, 0
    intpl jit_gte_intpl_11, 1, 1

    /* Exact zero-stack DPCS (Depth Cueing Single).
     * Identical to INTPL except the initial accumulator is RGBC[r,g,b] << 16
     * (equivalently (RGBC[r,g,b] << 4) << 12) instead of IR[1..3] << 12. */
    .macro dpcs_channel name, lane, sf, lm
    lbu     $v0, (24 + \lane)($a0)      /* unsigned R/G/B from RGBC */
    lw      $v1, (212 + 4 * \lane)($a0) /* signed far color */
    sll     $v0, $v0, 4                 /* rgb << 4 (0..4080) */
    dsubu   $v1, $v1, $v0
    sll     $at, $v1, 0
    bne     $at, $v1, \name\()_overflow\lane
    sll     $v0, $v0, 12                /* rgb << 16 */
\name\()_interpolate\lane:
    .if !\sf
    sll     $at, $at, 12
    .endif
    pmaxw   $v1, $at, $t8
    pminw   $v1, $v1, $t9
    sll     $v1, $v1, 0
    beq     $v1, $at, 1f
    mult    $v1, $v1, $a1
    lui     $at, ((0x0100 >> \lane) | (0x8000 * (1 - \lane / 2)))
    or      $a2, $a2, $at
1:
    addu    $v0, $v0, $v1
    .if \sf
    sra     $v0, $v0, 12
    .endif
    sw      $v0, (100 + 4 * \lane)($a0)
    .if \lm
    pmaxw   $v1, $v0, $zero
    .else
    pmaxw   $v1, $v0, $t8
    .endif
    pminw   $v1, $v1, $t9
    sll     $v1, $v1, 0
    sw      $v1, (36 + 4 * \lane)($a0)
    beq     $v1, $v0, 2f
    sra     $v0, $v0, 4
    lui     $at, ((0x0100 >> \lane) | (0x8000 * (1 - \lane / 2)))
    or      $a2, $a2, $at
2:
    ori     $at, $zero, 255
    pmaxw   $v1, $v0, $zero
    pminw   $v1, $v1, $at
    sll     $v1, $v1, 0
    beq     $v1, $v0, 3f
    sll     $v1, $v1, (8 * \lane)
    lui     $at, (0x0020 >> \lane)
    or      $a2, $a2, $at
3:
    or      $a3, $a3, $v1
    .endm

    .macro dpcs name, sf, lm
    .balign 32
    .globl  \name
    .ent    \name
\name:
    lh      $a1, 32($a0)
    lw      $a3, 24($a0)
    lui     $at, 0xff00
    and     $a3, $a3, $at
    addu    $a2, $zero, $zero
    addiu   $t8, $zero, -32768
    ori     $t9, $zero, 32767
    dpcs_channel \name, 0, \sf, \lm
    dpcs_channel \name, 1, \sf, \lm
    dpcs_channel \name, 2, \sf, \lm
    lw      $v0, 84($a0)
    lw      $v1, 88($a0)
    sw      $v0, 80($a0)
    sw      $v1, 84($a0)
    sw      $a3, 88($a0)
    jr      $ra
    sw      $a2, 252($a0)
    intpl_overflow \name, 0
    intpl_overflow \name, 1
    intpl_overflow \name, 2
    .end    \name
    .endm

    dpcs jit_gte_dpcs_00, 0, 0
    dpcs jit_gte_dpcs_01, 0, 1
    dpcs jit_gte_dpcs_10, 1, 0
    dpcs jit_gte_dpcs_11, 1, 1
    .set pop
