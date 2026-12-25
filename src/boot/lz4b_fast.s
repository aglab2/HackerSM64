#define inbuf       $s0
#define token       $s1
#define outbuf      $s2
#define offset_shift $s3
#define len         $s4
#define next_line   $s5     /* first output line that is not in cache yet, minus 15 */
#define match_off   $s6     /* also the last offset, used by repeat matches */
#define v0_st       $s7
#define last_line   $s8     /* end of the last line that can be created, minus 15 */

#define dma_ptr     $v0

#define shift       $t9
#define match_len   $t7
#define prev_off    $a2     /* offset before the last one, saved in .Ldma_wait */
#define const_7     $a3     /* constants, restored in .Ldma_wait */
#define const_31    $v1

#define DMA_CTX     0x10
#define SAVED_RA    0x3C
#define SAVED_PREV  0x40

#define CACHE_CREATE_DIRTY_EXCLUSIVE_D 0x0D

#ifdef LZ4B
    .section .text.lz4b_unpack_fast
	.p2align 5
    .globl lz4b_unpack_fast 
    .func lz4b_unpack_fast
    .set noat
    .set noreorder

lz4b_unpack_fast:
    addiu $sp, $sp, -0x48
    sw $ra, 0x14($sp)
    sw $s0, 0x18($sp)
    sw $s1, 0x1c($sp)
    sw $s2, 0x20($sp)
    sw $s3, 0x24($sp)
    sw $s4, 0x28($sp)
    sw $s5, 0x2C($sp)
    sw $s6, 0x30($sp)
    sw $s7, 0x34($sp)
    sw $s8, 0x38($sp)
    sw $a2, DMA_CTX($sp)

    lw $t0, 4($a0)                              # decompressed size
    lbu offset_shift, 8($a0)
    move outbuf, $a1

    li $t1, -16
    addiu next_line, outbuf, 15                 # first line that starts inside of the output
    and next_line, $t1
    addiu next_line, -15
    addu last_line, outbuf, $t0                 # line that has the end of the output is not created
    and last_line, $t1
    addiu last_line, -15

    move dma_ptr, $a0
    addiu inbuf, $a0, 16

    li match_off, 0
    li prev_off, 0
    li const_7, 7
    b .Lloop
     li const_31, 31

.Lmatch:
    sltiu $t0, match_off, 8
    bnez $t0, .Lmatch_overlap                   # 8-byte copy is always fine for offsets >= 8
     subu v0_st, outbuf, match_off              # calculate start of match

.Lmatch8_loop:                                  # 8-byte copies, line is created once per 2 of them
    subu $t2, outbuf, next_line
    bgezal $t2, .Lcreate_line
     ldl $t0, 0(v0_st)                          # load 8 bytes
    ldr $t0, 7(v0_st)
    addiu match_len, -8
    sdl $t0, 0(outbuf)                          # store 8 bytes
    sdr $t0, 7(outbuf)
    blez match_len, .Lmatch8_end                # check we went past match_len
     addiu outbuf, 8
    ldl $t0, 8(v0_st)
    ldr $t0, 15(v0_st)
    addiu match_len, -8
    addiu v0_st, 16
    sdl $t0, 0(outbuf)
    sdr $t0, 7(outbuf)
    bgtz match_len, .Lmatch8_loop
     addiu outbuf, 8
.Lmatch8_end:
    addu outbuf, match_len                      # adjust pointer remove extra bytes

.Lloop:                                         # tokens are described in tools/lz4bpack.c
    subu $t0, inbuf, dma_ptr
    bgezal $t0, .Ldma_wait
     addiu inbuf, 1
    lb token, -1(inbuf)
    lbu $t0, 0(inbuf)                           # offset if there are no literals
    sltiu $t1, token, -64                       # 11xxxxxx has no literals
    beqz $t1, .Lno_literals
     srl len, token, 3
    andi len, 7
    beqz len, .Llarge_literals
     ldl $t0, 0(inbuf)
    ldr $t0, 7(inbuf)
    subu $t2, outbuf, next_line
    bgezal $t2, .Lcreate_line
     addu inbuf, len
    sdl $t0, 0(outbuf)
    sdr $t0, 7(outbuf)
    addu outbuf, len

.Lmatch_part:
    andi len, token, 7
    bltz token, .Lfar_offset
     andi $t1, token, 0x40
    bnez $t1, .Lrepeat
     lbu $t0, 0(inbuf)
    move prev_off, match_off
    addiu inbuf, 1
    addiu match_len, len, 2
    bne len, const_7, .Lmatch                   # match length is complete
     sllv match_off, $t0, offset_shift
.Lmatch_varint:
    lb len, 0(inbuf)
    addiu inbuf, 1
    bltzal len, .Lread_large_amount
     andi len, 0x7f
    b .Lmatch
     addu match_len, len

.Lrepeat:                                       # match_off is already correct
    bne len, const_7, .Lmatch
     addiu match_len, len, 1
    b .Lmatch_varint
     nop

.Lno_literals:
    andi $t1, token, 0x20
    bnez $t1, .Lno_literals_far
     andi len, token, 31
    move prev_off, match_off
    addiu inbuf, 1
    addiu match_len, len, 2
    bne len, const_31, .Lmatch
     sllv match_off, $t0, offset_shift
    b .Lmatch_varint
     nop

.Lno_literals_far:
    andi len, 15
    andi $t1, token, 0x10
    beqz $t1, .Lfar_offset_no_literals
     li $t3, 15
    move $t0, match_off
    move match_off, prev_off
    move prev_off, $t0
    bne len, $t3, .Lmatch
     addiu match_len, len, 2
    b .Lmatch_varint
     nop

.Lfar_offset:
    lbu $t0, 0(inbuf)
    li $t3, 7
.Lfar_offset_no_literals:                       # $t0 is the first byte of the offset
    lbu $t1, 1(inbuf)
    move prev_off, match_off
    sll $t0, 8
    or match_off, $t0, $t1
    beqz match_off, .Lend
     addiu inbuf, 2
    addiu match_len, len, 3
    bne len, $t3, .Lmatch
     sllv match_off, match_off, offset_shift
    b .Lmatch_varint
     nop

.Lmatch_overlap:                                # offset is 1-7
    slt $t0, match_off, match_len
    beqz $t0, .Lmatch8_loop                     # match does not overlap with itself
     li $t2, 2
    beq match_off, $t2, .Lfill_offset2
     lbu $t0, 0(v0_st)
    li $t2, 4
    beq match_off, $t2, .Lfill_offset4
     li $t2, 1
    beq match_off, $t2, .Lfill_offset1
     nop

.Lmatch1_loop:                                  # 1-byte copy loop, offsets 3, 5, 6, 7
    lbu $t0, 0(v0_st)                           # load 1 byte
    addiu v0_st, 1
    sb $t0, 0(outbuf)                           # store 1 byte
    addiu match_len, -1
    bgtz match_len, .Lmatch1_loop               # check we went past match_len
     addiu outbuf, 1

    addiu $t0, outbuf, 15                       # lines were not created in the loop above, skip them
    li $t1, -16
    and $t0, $t1
    addiu $t0, -15
    subu $t1, $t0, next_line
    blez $t1, .Lloop
     nop
    b .Lloop
     move next_line, $t0

.Lfill_offset1:                                 # repeat the pattern to all 8 bytes of $t0
    sll $t1, $t0, 8
    b .Lfill_pattern2
     or $t0, $t1
.Lfill_offset2:
    lbu $t1, 1(v0_st)
    sll $t0, 8
    or $t0, $t1
.Lfill_pattern2:
    sll $t1, $t0, 16
    b .Lfill_pattern4
     or $t0, $t1
.Lfill_offset4:
    lwl $t0, 0(v0_st)
    lwr $t0, 3(v0_st)
.Lfill_pattern4:
    dsll32 $t1, $t0, 0
    dsrl32 $t0, $t1, 0
    or $t0, $t1
.Lfill_loop:
    subu $t2, outbuf, next_line
    bgezal $t2, .Lcreate_line
     addiu match_len, -8
    sdl $t0, 0(outbuf)
    sdr $t0, 7(outbuf)
    bgtz match_len, .Lfill_loop
     addiu outbuf, 8
    b .Lloop
     addu outbuf, match_len


.Llarge_literals:
    lb len, 0(inbuf)
    addiu inbuf, 1
    bltzal len, .Lread_large_amount
     andi len, 0x7f
    move v0_st, inbuf
    addiu len, 8
    addu inbuf, len
.Lcopy_lit:
    subu $t0, v0_st, dma_ptr
    bgezal $t0, .Ldma_wait
     addiu len, -8
    subu $t2, outbuf, next_line
    bgezal $t2, .Lcreate_line
     addiu v0_st, 8
    ldl $t0, -8(v0_st)
    ldr $t0, -1(v0_st)
    sdl $t0, 0(outbuf)
    sdr $t0, 7(outbuf)
    bgtz len, .Lcopy_lit
     addiu outbuf, 8
    subu $t0, inbuf, dma_ptr
    bgezal $t0, .Ldma_wait
     addu outbuf, len
    b .Lmatch_part
     nop

.Lend:
    lw $ra, 0x14($sp)
    lw $s0, 0x18($sp)
    lw $s1, 0x1c($sp)
    lw $s2, 0x20($sp)
    lw $s3, 0x24($sp)
    lw $s4, 0x28($sp)
    lw $s5, 0x2C($sp)
    lw $s6, 0x30($sp)
    lw $s7, 0x34($sp)
    lw $s8, 0x38($sp)
    jr $ra
     addiu $sp, $sp, 0x48

# Updates dma_ptr, clobbers all temporary registers except for prev_off and constants
.Ldma_wait:
    lw $a0, DMA_CTX($sp)
    sw $ra, SAVED_RA($sp)
    jal dma_async_ctx_read
     sw prev_off, SAVED_PREV($sp)
    lw $ra, SAVED_RA($sp)
    lw prev_off, SAVED_PREV($sp)
    li const_7, 7
    jr $ra
     li const_31, 31

# Must be called before up to 16 bytes are written to outbuf if outbuf >= next_line.
# Clobbers only $a1
.Lcreate_line:
    slt $a1, next_line, last_line
    beqz $a1, .Lcreate_line_skip
     addiu next_line, 16
    cache CACHE_CREATE_DIRTY_EXCLUSIVE_D, (15 - 16)(next_line)
.Lcreate_line_skip:
    jr $ra
     nop

.Lread_large_amount:
    li shift, 7
.Lread_large_amount_loop:
    lb $t0, 0(inbuf)
    addiu inbuf, 1
    andi $t1, $t0, 0x7f
    sllv $t1, $t1, shift
    or len, $t1
    bltz $t0, .Lread_large_amount_loop
     addiu shift, 7
    jr $ra
     nop

.endfunc

#endif
