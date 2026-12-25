#define inbuf       $s0
#define token       $s1
#define outbuf      $s2
#define offset_shift $s3
#define len         $s4
#define next_line   $s5     /* first output line that is not in cache yet, minus 15 */
#define match_off   $s6     /* also the last offset, used by repeat matches */
#define v0_st       $s7
#define last_line   $s8     /* last 2 lines that can be created start before this, minus 15 */

#define dma_ptr     $v0

#define shift       $t9
#define match_len   $t7
#define prev_off    $a2     /* offset before the last one, saved in .Ldma_wait */
#define const_7     $a3     /* constant, restored in .Ldma_wait */

#define DMA_CTX     0x10
#define SAVED_RA    0x3C
#define SAVED_PREV  0x40
#define SAVED_RA2   0x44

/*
 * Data is valid for 16 bytes after the address from 'dma_async_ctx_read', which is enough for any token without
 * its literals or with short ones. Tokens without varint never unpack to less than their own size, and lines are
 * created every 32 bytes of the output, so up to 32 more bytes are read between the checks.
 */
#define DMA_MARGIN  32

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
    addiu last_line, -15 - 16                   # lines are created in pairs

    move dma_ptr, $a0
    addiu inbuf, $a0, 16

    li match_off, 0
    li prev_off, 0
    b .Lloop_dma
     li const_7, 7

# Instructions are ordered to not use the loaded value right after the load
# and to not access memory right after the store, both stall for a cycle.

.Lmatch_short:                                  # match_len <= 8, output lines are already created
    subu v0_st, outbuf, match_off               # calculate start of match
    ldl $t0, 0(v0_st)
    ldr $t0, 7(v0_st)
    sltiu $t1, match_off, 8                     # 8-byte copy is always fine for offsets >= 8
    sdl $t0, 0(outbuf)                          # bytes before outbuf are intact, so overlap can be fixed later
    bnez $t1, .Lmatch_short_overlap
     sdr $t0, 7(outbuf)
    addu outbuf, match_len

# Tokens are described in tools/lz4bpack.c
# DMA is only checked when lines are created, see DMA_MARGIN. Everything that creates lines by itself or has
# a varint must return to .Lloop_dma instead.
.Lloop:
    subu $t2, outbuf, next_line
.Lloop_checked:
    bgezal $t2, .Lcreate_lines_dma              # enough for up to 7 literals and first 8 bytes of the match
     lb token, 0(inbuf)
    lbu $t0, 1(inbuf)                           # offset if there are no literals
    bgez token, .Lliterals_near
     andi $t1, token, 0x40
    beqz $t1, .Lliterals_far
     andi $t1, token, 0x20
    bnez $t1, .Lno_literals_far
     andi len, token, 31

    move prev_off, match_off                    # 110MMMMM
    addiu inbuf, 2
    sllv match_off, $t0, offset_shift
    sltiu $t1, len, 7
    bnez $t1, .Lmatch_short
     addiu match_len, len, 2
    li $t1, 31
    bne len, $t1, .Lmatch_long
     nop

.Lmatch_varint:
    lb len, 0(inbuf)
    addiu inbuf, 1
    bltzal len, .Lread_large_amount
     andi len, 0x7f
    addu match_len, len

.Lmatch_long:                                   # match_len >= 8, lines are created only for the first 8 bytes
    subu v0_st, outbuf, match_off
    ldl $t0, 0(v0_st)
    ldr $t0, 7(v0_st)
    sltiu $t1, match_off, 8
    sdl $t0, 0(outbuf)
    bnez $t1, .Lmatch_overlap
     sdr $t0, 7(outbuf)
    addiu match_len, -8
    blez match_len, .Lmatch_long_end
     addiu outbuf, 8
.Lmatch_long_loop:                              # lines are checked once per 2 copies
    subu $t2, outbuf, next_line
    bgezal $t2, .Lcreate_lines
     ldl $t0, 8(v0_st)
    ldr $t0, 15(v0_st)
    addiu match_len, -8
    sdl $t0, 0(outbuf)
    addiu v0_st, 16
    sdr $t0, 7(outbuf)
    blez match_len, .Lmatch_long_end            # check we went past match_len
     addiu outbuf, 8
    ldl $t0, 0(v0_st)
    ldr $t0, 7(v0_st)
    addiu match_len, -8
    sdl $t0, 0(outbuf)
    addiu outbuf, 8
    bgtz match_len, .Lmatch_long_loop
     sdr $t0, -1(outbuf)
.Lmatch_long_end:
    addu outbuf, match_len                      # adjust pointer remove extra bytes
.Lloop_dma:
    subu $t0, inbuf, dma_ptr
    bltz $t0, .Lloop_checked
     subu $t2, outbuf, next_line
    bal .Ldma_wait                              # this also updates $t2
     nop
    b .Lloop_checked
     nop

.Lliterals_near:                                # 00LLLMMM
    bnez $t1, .Lliterals_repeat
     srl len, token, 3
    beqz len, .Llarge_literals
     ldl $t0, 1(inbuf)
    ldr $t0, 8(inbuf)
    addu inbuf, len
    sdl $t0, 0(outbuf)
    andi match_len, token, 7
    sdr $t0, 7(outbuf)
.Lnear_part:                                    # inbuf is 1 byte behind in all of these
    addu outbuf, len
    lbu $t0, 1(inbuf)
    move prev_off, match_off
    addiu inbuf, 2
    sllv match_off, $t0, offset_shift
    bne match_len, const_7, .Lmatch_short
     addiu match_len, 2
    b .Lmatch_varint
     nop

.Lliterals_repeat:                              # 01LLLMMM, match_off is already correct
    andi len, 7
    beqz len, .Llarge_literals
     ldl $t0, 1(inbuf)
    ldr $t0, 8(inbuf)
    addu inbuf, len
    sdl $t0, 0(outbuf)
    andi match_len, token, 7
    sdr $t0, 7(outbuf)
.Lrepeat_part:
    addu outbuf, len
    addiu inbuf, 1
    bne match_len, const_7, .Lmatch_short
     addiu match_len, 1
    b .Lmatch_varint
     nop

.Lliterals_far:                                 # 10LLLMMM
    srl len, token, 3
    andi len, 7
    beqz len, .Llarge_literals
     ldl $t0, 1(inbuf)
    ldr $t0, 8(inbuf)
    addu inbuf, len
    sdl $t0, 0(outbuf)
    andi match_len, token, 7
    sdr $t0, 7(outbuf)
.Lfar_part:
    addu outbuf, len
    lbu $t0, 1(inbuf)
    lbu $t1, 2(inbuf)
    move prev_off, match_off
    sll $t0, 8
    or match_off, $t0, $t1
    beqz match_off, .Lend
     addiu inbuf, 3
    sllv match_off, match_off, offset_shift
    sltiu $t1, match_len, 6
    bnez $t1, .Lmatch_short
     addiu match_len, 3
    li $t1, 7 + 3
    beq match_len, $t1, .Lmatch_varint
     nop
    b .Lmatch_long
     nop

.Lno_literals_far:
    andi $t1, token, 0x10
    bnez $t1, .Lno_literals_repeat
     andi len, token, 15
    lbu $t1, 2(inbuf)                           # 1110MMMM
    move prev_off, match_off
    sll $t0, 8
    or match_off, $t0, $t1
    beqz match_off, .Lend
     addiu inbuf, 3
    sllv match_off, match_off, offset_shift
    sltiu $t1, len, 6
    bnez $t1, .Lmatch_short
     addiu match_len, len, 3
    li $t1, 15
    beq len, $t1, .Lmatch_varint
     nop
    b .Lmatch_long
     nop

.Lno_literals_repeat:                           # 1111MMMM
    move $t0, match_off
    move match_off, prev_off
    move prev_off, $t0
    addiu inbuf, 1
    sltiu $t1, len, 7
    bnez $t1, .Lmatch_short
     addiu match_len, len, 2
    li $t1, 15
    beq len, $t1, .Lmatch_varint
     nop
    b .Lmatch_long
     nop

.Lmatch_short_overlap:                          # offset is 1-7, 8 bytes are already copied
    slt $t1, match_off, match_len
    beqz $t1, .Lloop                            # match does not overlap with itself
     addu outbuf, match_len
    subu outbuf, match_len
.Lmatch_overlap:
    li $t2, 2
    beq match_off, $t2, .Lfill_offset2
     lbu $t0, 0(v0_st)
    li $t2, 4
    beq match_off, $t2, .Lfill_offset4
     li $t2, 1
    beq match_off, $t2, .Lfill_offset1
     sll $t1, $t0, 8

.Lmatch1_loop:                                  # 1-byte copy loop, offsets 3, 5, 6, 7
    lbu $t0, 0(v0_st)                           # load 1 byte
    addiu v0_st, 1
    addiu match_len, -1
    sb $t0, 0(outbuf)                           # store 1 byte
    bgtz match_len, .Lmatch1_loop               # check we went past match_len
     addiu outbuf, 1

    addiu $t0, outbuf, 15                       # lines were not created in the loop above, skip them
    li $t1, -16
    and $t0, $t1
    addiu $t0, -15
    subu $t1, $t0, next_line
    blez $t1, .Lloop_dma
     nop
    b .Lloop_dma
     move next_line, $t0

.Lfill_offset4:                                 # repeat the pattern to all 8 bytes of $t0
    lwl $t0, 0(v0_st)
    lwr $t0, 3(v0_st)
    dsll32 $t1, $t0, 0
    b .Lfill_pattern8
     dsrl32 $t0, $t1, 0
.Lfill_offset2:
    lbu $t1, 1(v0_st)
    sll $t0, 8
.Lfill_offset1:
    or $t0, $t1
    dsll $t1, $t0, 16
    or $t0, $t1
    dsll32 $t1, $t0, 0
.Lfill_pattern8:
    or $t0, $t1
    subu $t2, outbuf, next_line
.Lfill_loop:
    bgezal $t2, .Lcreate_lines
     addiu match_len, -8
    sdl $t0, 0(outbuf)
    addiu outbuf, 8
    sdr $t0, -1(outbuf)
    bgtz match_len, .Lfill_loop
     subu $t2, outbuf, next_line
    b .Lloop_dma
     addu outbuf, match_len

.Llarge_literals:                               # $t0 is not used, inbuf is still at the token
    lb len, 1(inbuf)
    addiu inbuf, 2
    bltzal len, .Lread_large_amount
     andi len, 0x7f
    move v0_st, inbuf
    addiu len, 8
    addu inbuf, len
    addiu inbuf, -1                             # 1 byte behind, same as after the short literals
.Lcopy_lit:                                     # DMA and lines are checked once per 2 copies
    subu $t0, v0_st, dma_ptr
    bgezal $t0, .Ldma_wait
     subu $t2, outbuf, next_line
    bgezal $t2, .Lcreate_lines
     ldl $t0, 0(v0_st)
    ldr $t0, 7(v0_st)
    addiu len, -8
    sdl $t0, 0(outbuf)
    addiu v0_st, 16
    sdr $t0, 7(outbuf)
    blez len, .Lcopy_lit_end
     addiu outbuf, 8
    ldl $t0, -8(v0_st)
    ldr $t0, -1(v0_st)
    addiu len, -8
    sdl $t0, 0(outbuf)
    addiu outbuf, 8
    bgtz len, .Lcopy_lit
     sdr $t0, -1(outbuf)
.Lcopy_lit_end:
    addu outbuf, len
    subu $t0, inbuf, dma_ptr
    bgezal $t0, .Ldma_wait
     subu $t2, outbuf, next_line
    bgezal $t2, .Lcreate_lines                  # for the first 8 bytes of the match
     li len, 0                                  # outbuf is already correct
    bltz token, .Lfar_part
     andi match_len, token, 7
    andi $t1, token, 0x40
    bnez $t1, .Lrepeat_part
     nop
    b .Lnear_part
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

# Updates dma_ptr and $t2, clobbers all temporary registers except for prev_off and const_7
.Ldma_wait:
    lw $a0, DMA_CTX($sp)
    sw $ra, SAVED_RA($sp)
    jal dma_async_ctx_read
     sw prev_off, SAVED_PREV($sp)
    lw $ra, SAVED_RA($sp)
    lw prev_off, SAVED_PREV($sp)
    lui $t0, 0x8080                             # returned when there is nothing left to wait for
    beq dma_ptr, $t0, .Ldma_wait_end
     li const_7, 7
    addiu dma_ptr, -DMA_MARGIN
.Ldma_wait_end:
    jr $ra
     subu $t2, outbuf, next_line

# Same as .Lcreate_lines but clobbers everything that .Ldma_wait does
.Lcreate_lines_dma:
    subu $a1, inbuf, dma_ptr
    bltz $a1, .Lcreate_lines_checked
     slt $a1, next_line, last_line
    sw $ra, SAVED_RA2($sp)
    bal .Ldma_wait
     nop
    lw $ra, SAVED_RA2($sp)

# Must be called before up to 16 bytes are written to outbuf if outbuf >= next_line.
# Clobbers only $a1
.Lcreate_lines:
    slt $a1, next_line, last_line
.Lcreate_lines_checked:
    beqz $a1, .Lcreate_lines_skip
     addiu next_line, 32
    cache CACHE_CREATE_DIRTY_EXCLUSIVE_D, (15 - 32)(next_line)
    jr $ra
     cache CACHE_CREATE_DIRTY_EXCLUSIVE_D, (15 - 16)(next_line)
.Lcreate_lines_skip:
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
