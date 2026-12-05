    .set push
    .set noreorder
    .text

/* uint32_t ee_spu_mix_batch(const int16_t *dec, int32_t *ml, int32_t *mr,
 *                           int batch, uint32_t spos, uint32_t v_pitch,
 *                           int32_t vol_l, int32_t vol_r);
 *
 * Bit-exact 128-bit EE MMI SIMD voice accumulator:
 *   ml[b] += (dec[spos >> 12] * vol_l) >> 15;
 *   mr[b] += (dec[spos >> 12] * vol_r) >> 15;
 * Assumes (uintptr_t)ml and (uintptr_t)mr have the same mod-16 alignment
 * (guaranteed for 16-byte aligned mix_buf_l/mix_buf_r at identical offset+s)
 * and vol_l, vol_r fit in int16_t ([-32768, 32767]).
 */
    .balign 16
    .globl ee_spu_mix_batch
    .ent ee_spu_mix_batch
ee_spu_mix_batch:
    blez    $a3, .Lmix_done
    nop
    slti    $t0, $a3, 4
    bnez    $t0, .Lmix_scalar
    nop

    /* Scalar prologue until ml/mr are 16-byte aligned (0..3 samples). */
.Lmix_align:
    andi    $t0, $a1, 15
    beqz    $t0, .Lmix_simd_prep
    nop
    srl     $t0, $a4, 12
    sll     $t0, $t0, 1
    addu    $t0, $a0, $t0
    lh      $t0, 0($t0)
    mult    $t0, $a6
    mult1   $t0, $a7
    lw      $t1, 0($a1)
    lw      $t2, 0($a2)
    mflo    $t3
    mflo1   $t8
    sra     $t3, $t3, 15
    sra     $t8, $t8, 15
    addu    $t1, $t1, $t3
    addu    $t2, $t2, $t8
    sw      $t1, 0($a1)
    sw      $t2, 0($a2)
    addu    $a4, $a4, $a5
    addiu   $a1, $a1, 4
    addiu   $a2, $a2, 4
    addiu   $a3, $a3, -1
    bgtz    $a3, .Lmix_align
    nop
    jr      $ra
    move    $v0, $a4

.Lmix_simd_prep:
    slti    $t0, $a3, 4
    bnez    $t0, .Lmix_scalar
    nop
    /* Broadcast vol_l ($a6) into $t8 and vol_r ($a7) into $t9 (8 halfwords). */
    pcpyld  $t8, $a6, $a6
    pcpyh   $t8, $t8
    pcpyld  $t9, $a7, $a7
    pcpyh   $t9, $t9

    /* Dedicated unity-pitch (0x1000) loop avoids per-sample shifts & adds. */
    ori     $t0, $zero, 0x1000
    bne     $a5, $t0, .Lmix_simd_loop
    nop
    srl     $t0, $a4, 12
    sll     $t0, $t0, 1
    addu    $v1, $a0, $t0           /* v1 = &dec[spos >> 12] */

.Lmix_unity_loop:
    lh      $t0, 0($v1)
    lh      $t1, 2($v1)
    lh      $t2, 4($v1)
    lh      $t3, 6($v1)
    addiu   $v1, $v1, 8
    pextlw  $t0, $t1, $t0
    pextlw  $t2, $t3, $t2
    pcpyld  $v0, $t2, $t0           /* [p0, p1, p2, p3] in even halfwords */
    lq      $t0, 0($a1)
    lq      $t1, 0($a2)
    pmulth  $t2, $v0, $t8
    psraw   $t2, $t2, 15
    paddw   $t0, $t0, $t2
    sq      $t0, 0($a1)
    pmulth  $t3, $v0, $t9
    psraw   $t3, $t3, 15
    paddw   $t1, $t1, $t3
    sq      $t1, 0($a2)
    addiu   $a4, $a4, 0x4000
    addiu   $a1, $a1, 16
    addiu   $a2, $a2, 16
    addiu   $a3, $a3, -4
    slti    $t0, $a3, 4
    beqz    $t0, .Lmix_unity_loop
    nop
    b       .Lmix_tail
    nop

.Lmix_simd_loop:
    srl     $t0, $a4, 12
    addu    $a4, $a4, $a5
    sll     $t0, $t0, 1
    addu    $t0, $a0, $t0
    lh      $t0, 0($t0)

    srl     $t1, $a4, 12
    addu    $a4, $a4, $a5
    sll     $t1, $t1, 1
    addu    $t1, $a0, $t1
    lh      $t1, 0($t1)

    srl     $t2, $a4, 12
    addu    $a4, $a4, $a5
    sll     $t2, $t2, 1
    addu    $t2, $a0, $t2
    lh      $t2, 0($t2)

    srl     $t3, $a4, 12
    addu    $a4, $a4, $a5
    sll     $t3, $t3, 1
    addu    $t3, $a0, $t3
    lh      $t3, 0($t3)

    pextlw  $t0, $t1, $t0
    pextlw  $t2, $t3, $t2
    pcpyld  $v0, $t2, $t0           /* [p0, p1, p2, p3] in even halfwords */
    lq      $t0, 0($a1)
    lq      $t1, 0($a2)
    pmulth  $t2, $v0, $t8
    psraw   $t2, $t2, 15
    paddw   $t0, $t0, $t2
    sq      $t0, 0($a1)
    pmulth  $t3, $v0, $t9
    psraw   $t3, $t3, 15
    paddw   $t1, $t1, $t3
    sq      $t1, 0($a2)
    addiu   $a1, $a1, 16
    addiu   $a2, $a2, 16
    addiu   $a3, $a3, -4
    slti    $t0, $a3, 4
    beqz    $t0, .Lmix_simd_loop
    nop

.Lmix_tail:
    blez    $a3, .Lmix_done
    nop
.Lmix_scalar:
    srl     $t0, $a4, 12
    sll     $t0, $t0, 1
    addu    $t0, $a0, $t0
    lh      $t0, 0($t0)
    mult    $t0, $a6
    mult1   $t0, $a7
    lw      $t1, 0($a1)
    lw      $t2, 0($a2)
    mflo    $t3
    mflo1   $t8
    sra     $t3, $t3, 15
    sra     $t8, $t8, 15
    addu    $t1, $t1, $t3
    addu    $t2, $t2, $t8
    sw      $t1, 0($a1)
    sw      $t2, 0($a2)
    addu    $a4, $a4, $a5
    addiu   $a1, $a1, 4
    addiu   $a2, $a2, 4
    addiu   $a3, $a3, -1
    bgtz    $a3, .Lmix_scalar
    nop
.Lmix_done:
    jr      $ra
    move    $v0, $a4
    .end ee_spu_mix_batch

/* void ee_spu_mix_and_clamp(const int32_t *ml, const int32_t *mr,
 *                           int16_t *out, int num_samples,
 *                           int32_t vol_l, int32_t vol_r);
 *
 * Bit-exact 128-bit EE MMI clamp, master volume scale, and stereo interleave.
 * ml, mr, and out must be 16-byte aligned; vol_l, vol_r fit in int16_t.
 */
    .balign 16
    .globl ee_spu_mix_and_clamp
    .ent ee_spu_mix_and_clamp
ee_spu_mix_and_clamp:
    blez    $a3, .Lclamp_done
    nop
    /* Build [-32768]x4 in $t0 and [32767]x4 in $t1. */
    addiu   $t0, $zero, -32768
    pextlw  $t0, $t0, $t0
    pcpyld  $t0, $t0, $t0
    ori     $t1, $zero, 32767
    pextlw  $t1, $t1, $t1
    pcpyld  $t1, $t1, $t1

    slti    $t2, $a3, 4
    bnez    $t2, .Lclamp_scalar
    nop

    pcpyld  $t8, $a4, $a4
    pcpyh   $t8, $t8
    pcpyld  $t9, $a5, $a5
    pcpyh   $t9, $t9

.Lclamp_simd:
    lq      $v0, 0($a0)
    lq      $v1, 0($a1)
    pmaxw   $v0, $v0, $t0
    pminw   $v0, $v0, $t1
    pmaxw   $v1, $v1, $t0
    pminw   $v1, $v1, $t1
    pmulth  $v0, $v0, $t8
    psraw   $v0, $v0, 15
    pmaxw   $v0, $v0, $t0
    pminw   $v0, $v0, $t1
    pmulth  $v1, $v1, $t9
    psraw   $v1, $v1, 15
    pmaxw   $v1, $v1, $t0
    pminw   $v1, $v1, $t1
    ppach   $v0, $zero, $v0
    ppach   $v1, $zero, $v1
    pextlh  $v0, $v1, $v0
    sq      $v0, 0($a2)
    addiu   $a0, $a0, 16
    addiu   $a1, $a1, 16
    addiu   $a2, $a2, 16
    addiu   $a3, $a3, -4
    slti    $t2, $a3, 4
    beqz    $t2, .Lclamp_simd
    nop

    blez    $a3, .Lclamp_done
    nop
.Lclamp_scalar:
    lw      $v0, 0($a0)
    lw      $v1, 0($a1)
    pmaxw   $v0, $v0, $t0
    pminw   $v0, $v0, $t1
    pmaxw   $v1, $v1, $t0
    pminw   $v1, $v1, $t1
    mult    $v0, $a4
    mult1   $v1, $a5
    mflo    $v0
    mflo1   $v1
    sra     $v0, $v0, 15
    sra     $v1, $v1, 15
    pmaxw   $v0, $v0, $t0
    pminw   $v0, $v0, $t1
    pmaxw   $v1, $v1, $t0
    pminw   $v1, $v1, $t1
    sh      $v0, 0($a2)
    sh      $v1, 2($a2)
    addiu   $a0, $a0, 4
    addiu   $a1, $a1, 4
    addiu   $a2, $a2, 4
    addiu   $a3, $a3, -1
    bgtz    $a3, .Lclamp_scalar
    nop
.Lclamp_done:
    jr      $ra
    nop
    .end ee_spu_mix_and_clamp
    .set pop
