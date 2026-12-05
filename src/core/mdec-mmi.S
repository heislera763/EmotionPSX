    .set push
    .set noreorder
    .text
    .balign 16
    .globl mdec_idct_axis
    .ent mdec_idct_axis
/* a0 points to one column of eight signed coefficients, spaced eight
 * halfwords apart. Each frequency has eight contiguous weights in a1.
 * a4 is the number of frequencies present, including frequency zero.
 * a3 selects intermediate halfwords (0) or saturated output words (1). */
mdec_idct_axis:
    por     $t0, $zero, $zero       /* sums for outputs 0,2,4,6 */
    por     $t1, $zero, $zero       /* sums for outputs 1,3,5,7 */
    sll     $t2, $a4, 4
    addu    $t2, $a0, $t2
.Lfrequency:
    lh      $t3, 0($a0)
    beqz    $t3, .Lnext
    addiu   $a0, $a0, 16
    lq      $v0, 0($a1)
    pcpyld  $t3, $t3, $t3
    pcpyh   $t3, $t3
    pmulth  $v1, $t3, $v0
    pmfhl.uw $t8
    psraw   $v1, $v1, 7
    psraw   $t8, $t8, 7
    paddw   $t0, $t0, $v1
    paddw   $t1, $t1, $t8
.Lnext:
    bne     $a0, $t2, .Lfrequency
    addiu   $a1, $a1, 16

    psllw   $t0, $t0, 15          /* retain the low 17 bits */
    bnez    $a3, .Lpixel
    psllw   $t1, $t1, 15
    psraw   $t0, $t0, 19          /* signed intermediate in bits 16..4 */
    psraw   $t1, $t1, 19
    pinteh  $t0, $t1, $t0
    jr      $ra
    sq      $t0, 0($a2)
.Lpixel:
    /* Packed signed byte saturation using a Q8 rounding bias. */
    psraw   $t0, $t0, 15
    psraw   $t1, $t1, 15
    addiu   $t3, $zero, 128
    pextlw  $t3, $t3, $t3
    pcpyld  $t3, $t3, $t3
    paddw   $t0, $t0, $t3
    paddw   $t1, $t1, $t3
    psraw   $t0, $t0, 8
    psraw   $t1, $t1, 8
    psubw   $v0, $zero, $t3       /* -128 */
    pnor    $t3, $v0, $zero       /*  127 */
    pmaxw   $t0, $t0, $v0
    pmaxw   $t1, $t1, $v0
    pminw   $t0, $t0, $t3
    pminw   $t1, $t1, $t3
    pextlw  $v1, $t1, $t0
    pextuw  $t8, $t1, $t0
    sq      $v1, 0($a2)
    jr      $ra
    sq      $t8, 16($a2)
    .end mdec_idct_axis
    .set pop

    .set push
    .set noreorder
    .section .rodata
    .balign 16
.Lcolor_factors:
    .rept 8
    .half 359
    .endr
    .rept 8
    .half -183
    .endr
    .rept 8
    .half 454
    .endr
    .rept 8
    .half -88
    .endr
    .rept 8
    .half 257
    .endr
    .rept 8
    .half 255
    .endr

    .text
    .balign 16
    .globl mdec_rgb24_quadrant
    .ent mdec_rgb24_quadrant
/* Convert one 8x8 luma quadrant into a 16-pixel RGB24 raster. Four
 * chroma samples apply to eight horizontal pixels on two adjacent rows. */
mdec_rgb24_quadrant:
    addiu   $sp, $sp, -96
    sq      $s0, 0($sp)
    sq      $s1, 16($sp)
    sq      $s2, 32($sp)
    sq      $s3, 48($sp)
    sq      $s4, 64($sp)
    sq      $s5, 80($sp)
    la      $t3, .Lcolor_factors
    lq      $s0, 0($t3)
    lq      $s1, 16($t3)
    lq      $s2, 32($t3)
    lq      $s3, 48($t3)
    lq      $s4, 64($t3)
    lq      $s5, 80($t3)
    addiu   $a4, $a0, 256
.Lpair:
    lq      $v0, 0($a1)
    lq      $v1, 0($a2)
    pmulth  $t0, $v0, $s0
    pmulth  $t1, $v0, $s1
    pmulth  $t2, $v1, $s2
    pmulth  $t3, $v1, $s3
    psraw   $t1, $t1, 5
    psllw   $t1, $t1, 5
    paddw   $t1, $t1, $t3
    /* Bits 6..0 cannot affect either the 17-bit wrap or rounding at
     * bit 7. Keep the exact signed offset in half-pixel units. */
    .irp channel,t0,t1,t2
    psraw   $\channel, $\channel, 7
    ppach   $\channel, $zero, $\channel
    pextlh  $\channel, $\channel, $\channel
    .endr
    addiu   $a5, $zero, 2
.Lrow:
    lq      $v0, 0($a0)
    lq      $v1, 16($a0)
    ppach   $t3, $v1, $v0
    psllh   $t3, $t3, 1
    .macro channel dst,bias
    paddh   \dst, $t3, \bias
    psllh   \dst, \dst, 6
    psrah   \dst, \dst, 6
    paddh   \dst, \dst, $s4
    psrah   \dst, \dst, 1
    pmaxh   \dst, \dst, $zero
    pminh   \dst, \dst, $s5
    .endm
    channel $v0,$t0
    channel $v1,$t1
    channel $a6,$t2
    /* Produce R,G,B,0 words, then compact each four pixels into
     * three aligned words. The guest DMA address can be 4 mod 16. */
    psllh   $v1, $v1, 8
    por     $v0, $v0, $v1
    pextlh  $t8, $a6, $v0
    pextuh  $t9, $a6, $v0
    .macro store4 reg,off
    pcpyud  $v1, \reg, \reg
    dsrl32  $v0, \reg, 0
    sll     $a7, $v0, 24
    or      $a7, $a7, \reg
    sw      $a7, \off($a3)
    srl     $v0, $v0, 8
    sll     $a7, $v1, 16
    or      $a7, $a7, $v0
    sw      $a7, \off+4($a3)
    dsrl32  $v0, $v1, 0
    sll     $v0, $v0, 8
    srl     $a7, $v1, 16
    or      $a7, $a7, $v0
    sw      $a7, \off+8($a3)
    .endm
    store4 $t8,0
    store4 $t9,12
    addiu   $a0, $a0, 32
    addiu   $a5, $a5, -1
    bnez    $a5, .Lrow
    addiu   $a3, $a3, 48
    addiu   $a1, $a1, 32
    bne     $a0, $a4, .Lpair
    addiu   $a2, $a2, 32
    lq      $s0, 0($sp)
    lq      $s1, 16($sp)
    lq      $s2, 32($sp)
    lq      $s3, 48($sp)
    lq      $s4, 64($sp)
    lq      $s5, 80($sp)
    jr      $ra
    addiu   $sp, $sp, 96
    .purgem channel
    .purgem store4
    .end mdec_rgb24_quadrant
    .set pop
