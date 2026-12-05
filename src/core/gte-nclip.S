    .set push
    .set noreorder
    .text
    .balign 16
    .globl jit_gte_nclip
    .ent jit_gte_nclip
jit_gte_nclip:
    /* a0 points to SXY0. Compute the signed determinant relative to
     * vertex 0. Each signed coordinate difference fits in 17 bits. */
    lh      $a1, 0($a0)         /* x0 */
    lh      $a2, 2($a0)         /* y0 */
    lh      $v0, 4($a0)         /* x1 */
    lh      $v1, 10($a0)        /* y2 */
    subu    $v0, $v0, $a1
    subu    $v1, $v1, $a2
    mult    $v0, $v1            /* (x1-x0)*(y2-y0) */
    lh      $v0, 8($a0)         /* x2 */
    lh      $v1, 6($a0)         /* y1 */
    subu    $a1, $a1, $v0
    subu    $a2, $v1, $a2
    madd    $a1, $a2            /* +(x0-x2)*(y1-y0) */
    lui     $a3, 0x8001         /* positive overflow and summary */
    lui     $a2, 0x8000
    ori     $a2, $a2, 0x8000    /* negative overflow and summary */
    mflo    $v0
    mfhi    $v1
    sw      $v0, 48($a0)
    sra     $a1, $v0, 31
    /* |area| <= 65535 squared. HI is either zero or minus one. */
    movn    $a3, $a2, $v1
    xor     $a1, $a1, $v1
    movz    $a3, $zero, $a1
    jr      $ra
    sw      $a3, 204($a0)
    .end jit_gte_nclip
    .set pop
