#define inbuf       $s0
#define token       $s1
#define outbuf      $s2
#define offset_shift $s3
#define len         $s4
#define next_line   $s5     /* first output line that is not in cache yet, minus 15 */
#define match_off   $s6     /* also the last offset, used by repeat matches */
#define v0_st       $s7
#define jump_base   $fp     /* constant, address of .Ltoken_handlers */

#define dma_ptr     $v0

#define shift       $t9
#define match_len   $t7
#define prev_off    $a2     /* offset before the last one, saved in .Ldma_wait */
#define const_7     $a3     /* constant, restored in .Ldma_wait */
#define const_15    $v1     /* same */

#define FIRST_LITERALS 8    /* copied by the token handlers, long literals have the varint after them */

#define DMA_CTX     0x10
#define SAVED_RA    0x3C
#define SAVED_PREV  0x40
#define SAVED_RA2   0x44

/*
 * Data is valid for 16 bytes after the address from 'dma_async_ctx_read', which is enough for any token with
 * up to 8 literals and the varint after them. Tokens without varint never unpack to less than their own size, and
 * lines are created every 32 bytes of the output, so up to 32 more bytes are read between the checks.
 * Long literals also copy 8 bytes after the varint before their first check.
 */
#define DMA_MARGIN  (32 + 8)

/*
 * Lines are created in pairs without checking for the end of the output, so up to 32 bytes after the output
 * (aligned to 16) are filled with garbage. Output buffer must have LZ4B_OUTPUT_PADDING bytes for that.
 */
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
    sw $fp, 0x38($sp)
    sw $a2, DMA_CTX($sp)

    lbu offset_shift, 8($a0)
    move outbuf, $a1
    la jump_base, .Ltoken_handlers

    li $t1, -16
    addiu next_line, outbuf, 15                 # first line that starts inside of the output
    and next_line, $t1
    addiu next_line, -15

    move dma_ptr, $a0
    addiu inbuf, $a0, 16

    li match_off, 0
    li prev_off, 0
    b .Lloop_dma_wait                           # nothing is loaded yet, token must not be read before that
     nop

# Instructions are ordered to not use the loaded value right after the load
# and to not access memory right after the store, both stall for a cycle.
# 'ldr' right after 'ldl' to the same register also stalls, so there is always something between them.

.Lmatch_short:                                  # match_len <= 8, output lines are already created
    subu v0_st, outbuf, match_off               # calculate start of match
    ldl $t0, 0(v0_st)
    lb token, 0(inbuf)                          # next token, .Lloop expects it to be loaded
    ldr $t0, 7(v0_st)
    sltiu $t1, match_off, 8                     # 8-byte copy is always fine for offsets >= 8
    sdl $t0, 0(outbuf)                          # bytes before outbuf are intact, so overlap can be fixed later
    bnez $t1, .Lmatch_short_overlap
     sdr $t0, 7(outbuf)
    addu outbuf, match_len

# Tokens are described in tools/lz4bpack.c
# DMA is only checked when lines are created, see DMA_MARGIN. Everything that creates lines by itself or has
# a varint must return to .Lloop_dma instead.
# Token is sign extended, so without literals it is 'M - 64', 'M - 32' or 'M - 16' and M does not have to be masked.
.Lloop:
    subu $t2, outbuf, next_line
.Lloop_checked:
    bgezal $t2, .Lcreate_lines_dma              # enough for up to 7 literals and first 8 bytes of the match
     andi len, token, 7                         # only used if there are literals
    andi $t1, token, 0xE0                       # handlers are 32 bytes apart, so this is already an offset
    addu $t1, jump_base
    jr $t1
     lbu $t0, 1(inbuf)                          # first byte of the offset

.Lno_literals_repeat:                           # 1111MMMM, token is M - 16
    move $t0, match_off
    move match_off, prev_off
    move prev_off, $t0
    addiu inbuf, 1
    sltiu $t1, token, 7 - 16
    bnez $t1, .Lmatch_short
     addiu match_len, token, 16 + 2
    li $t1, 15 - 16
.Lmatch_check_varint:                           # $t1 is the token with all bits of M set
    bne token, $t1, .Lmatch_long_copy
     subu v0_st, outbuf, match_off              # not used by varint

.Lmatch_varint:
    lb len, 0(inbuf)
    addiu inbuf, 1
    bltzal len, .Lread_large_amount
     andi len, 0x7f
    addu match_len, len

.Lmatch_long:                                   # match_len >= 8, lines are created only for the first 8 bytes
    subu v0_st, outbuf, match_off
.Lmatch_long_copy:
    ldl $t0, 0(v0_st)
    lb token, 0(inbuf)                          # same as in .Lmatch_short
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
    addiu match_len, -8
    ldr $t0, 15(v0_st)
    addiu outbuf, 8
    sdl $t0, -8(outbuf)
    blez match_len, .Lmatch_long_end            # check we went past match_len
     sdr $t0, -1(outbuf)
    addiu v0_st, 16
    ldl $t0, 0(v0_st)
    addiu match_len, -8
    ldr $t0, 7(v0_st)
    addiu outbuf, 8
    sdl $t0, -8(outbuf)
    bgtz match_len, .Lmatch_long_loop
     sdr $t0, -1(outbuf)
.Lmatch_long_end:
    addu outbuf, match_len                      # adjust pointer remove extra bytes
.Lloop_dma:
    subu $t0, inbuf, dma_ptr
    bltz $t0, .Lloop_checked
     subu $t2, outbuf, next_line
.Lloop_dma_wait:
    bal .Ldma_wait                              # this also updates $t2
     nop
    b .Lloop_checked
     lb token, 0(inbuf)

# Handlers for the highest 3 bits of the token. Each one but the last has to fit in 8 instructions, .org fails to
# assemble if it does not. Tokens with literals have 2 of them, because the third bit is a part of MMM.
# 'match_len' still has the type of the token above MMM: it is M, M + 8 or M - 16.
# First 8 literals are at the same place for any length, so they are loaded before checking it. Short ones are stored
# by the handler and '_part' together: 'sdr' does not fit here, and it would stall right after 'sdl' anyway.
    .balign 32
.Ltoken_handlers:
    ldl $t1, 2(inbuf)                           # 000MMLLL
    sra match_len, token, 3
    ldr $t1, 9(inbuf)
    addu inbuf, len
    bnez len, .Lnear_part
     sdl $t1, 0(outbuf)
    b .Llarge_near
     sdr $t1, 7(outbuf)
    .org .Ltoken_handlers + 0x20
    ldl $t1, 2(inbuf)                           # 001MMLLL
    sra match_len, token, 3
    ldr $t1, 9(inbuf)
    addu inbuf, len
    bnez len, .Lnear_part
     sdl $t1, 0(outbuf)
    b .Llarge_near
     sdr $t1, 7(outbuf)
    .org .Ltoken_handlers + 0x40
    ldl $t1, 1(inbuf)                           # 010MMLLL
    sra match_len, token, 3
    ldr $t1, 8(inbuf)
    addu inbuf, len
    bnez len, .Lrepeat_part
     sdl $t1, 0(outbuf)
    b .Llarge_literals
     sdr $t1, 7(outbuf)
    .org .Ltoken_handlers + 0x60
    ldl $t1, 1(inbuf)                           # 011MMLLL
    sra match_len, token, 3
    ldr $t1, 8(inbuf)
    addu inbuf, len
    bnez len, .Lrepeat_part
     sdl $t1, 0(outbuf)
    b .Llarge_literals
     sdr $t1, 7(outbuf)
    .org .Ltoken_handlers + 0x80
    ldl $t1, 3(inbuf)                           # 100MMLLL
    lbu $t2, 2(inbuf)                           # low byte of the offset
    ldr $t1, 10(inbuf)
    sra match_len, token, 3
    bnez len, .Lfar_part
     sdl $t1, 0(outbuf)
    b .Llarge_far
     sdr $t1, 7(outbuf)
    .org .Ltoken_handlers + 0xA0
    ldl $t1, 3(inbuf)                           # 101MMLLL
    lbu $t2, 2(inbuf)                           # low byte of the offset
    ldr $t1, 10(inbuf)
    sra match_len, token, 3
    bnez len, .Lfar_part
     sdl $t1, 0(outbuf)
    b .Llarge_far
     sdr $t1, 7(outbuf)
    .org .Ltoken_handlers + 0xC0
    addiu inbuf, 2                              # 110MMMMM, token is M - 64
    move prev_off, match_off
    sllv match_off, $t0, offset_shift
    sltiu $t1, token, 7 - 64
    bnez $t1, .Lmatch_short
     addiu match_len, token, 64 + 2
    b .Lmatch_check_varint
     li $t1, 31 - 64
    .org .Ltoken_handlers + 0xE0
    andi $t1, token, 0x10
    bnez $t1, .Lno_literals_repeat
     lbu $t1, 2(inbuf)
    move prev_off, match_off                    # 1110MMMM, token is M - 32
    sll $t0, 8
    or match_off, $t0, $t1
    beqz match_off, .Lend
     addiu inbuf, 3
    sllv match_off, match_off, offset_shift
    sltiu $t1, token, 6 - 32
    bnez $t1, .Lmatch_short
     addiu match_len, token, 32 + 3
    b .Lmatch_check_varint
     li $t1, 15 - 32

# Rest of the tokens with literals. inbuf is behind by the size of the token without literals, .Lfar_part also has
# to skip the literals. '_match' labels are for the long literals, everything but match_len is already updated there
.Lnear_part:
    move prev_off, match_off
    sdr $t1, 7(outbuf)
    addu outbuf, len
    addiu inbuf, 2
    sllv match_off, $t0, offset_shift
.Lnear_match:
    bne match_len, const_7, .Lmatch_short
     addiu match_len, 2
    b .Lmatch_varint
     nop

.Lrepeat_part:
    addiu inbuf, 1
    sdr $t1, 7(outbuf)
    addu outbuf, len
.Lrepeat_match:
    bne match_len, const_15, .Lmatch_short
     addiu match_len, 1 - 8
    b .Lmatch_varint
     nop

.Lfar_part:
    addu inbuf, len
    sdr $t1, 7(outbuf)
    addu outbuf, len
    move prev_off, match_off
    sll $t0, 8
    or match_off, $t0, $t2
    addiu inbuf, 3
    sllv match_off, match_off, offset_shift
.Lfar_match:
    beqz match_off, .Lend
     sltiu $t1, match_len, 6 - 16
    bnez $t1, .Lmatch_short
     addiu match_len, 16 + 3
    li $t1, 7 + 3
    beq match_len, $t1, .Lmatch_varint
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

# Offset is saved before the literals are copied, because .Ldma_wait clobbers temporary registers
.Llarge_far:                                    # inbuf is still at the token, first literals are already copied
    addiu inbuf, 1
    sll $t0, 8
    or $t0, $t2
.Llarge_near:
    move prev_off, match_off
    sllv match_off, $t0, offset_shift
    addiu inbuf, 1
.Llarge_literals:                               # inbuf is 1 byte before the literals, varint is after the first ones
    addiu inbuf, 1 + FIRST_LITERALS + 1
    lb len, -1(inbuf)
    addiu outbuf, FIRST_LITERALS
    bltzal len, .Lread_large_amount
     andi len, 0x7f
    beqz len, .Lcopy_lit_end
     addiu v0_st, inbuf, -16                    # loop starts with adding it back
    addu inbuf, len
.Lcopy_lit:                                     # DMA and lines are checked once per 2 copies, first one is already safe
    addiu v0_st, 16
    ldl $t0, 0(v0_st)
    addiu len, -8
    ldr $t0, 7(v0_st)
    addiu outbuf, 8
    sdl $t0, -8(outbuf)
    blez len, .Lcopy_lit_end
     sdr $t0, -1(outbuf)
    subu $t0, v0_st, dma_ptr                    # v0_st is 8 bytes behind, see DMA_MARGIN
    bgezal $t0, .Ldma_wait
     subu $t2, outbuf, next_line
    bgezal $t2, .Lcreate_lines
     ldl $t0, 8(v0_st)
    addiu len, -8
    ldr $t0, 15(v0_st)
    addiu outbuf, 8
    sdl $t0, -8(outbuf)
    bgtz len, .Lcopy_lit
     sdr $t0, -1(outbuf)
.Lcopy_lit_end:
    addu outbuf, len
    subu $t0, inbuf, dma_ptr
    bgezal $t0, .Ldma_wait
     subu $t2, outbuf, next_line
    bgezal $t2, .Lcreate_lines                  # for the first 8 bytes of the match
     sra match_len, token, 3
    bltz token, .Lfar_match
     andi $t1, token, 0x40
    beqz $t1, .Lnear_match
     nop
    b .Lrepeat_match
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
    lw $fp, 0x38($sp)
    jr $ra
     addiu $sp, $sp, 0x48

# Updates dma_ptr and $t2, clobbers all temporary registers except for prev_off and the constants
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
    li const_15, 15
    jr $ra
     subu $t2, outbuf, next_line

# Same as .Lcreate_lines but clobbers everything that .Ldma_wait does
.Lcreate_lines_dma:
    subu $t2, inbuf, dma_ptr
    bltz $t2, .Lcreate_lines_bumped
     addiu next_line, 32
    sw $ra, SAVED_RA2($sp)
    bal .Ldma_wait
     nop
    b .Lcreate_lines_bumped
     lw $ra, SAVED_RA2($sp)

# Must be called before up to 16 bytes are written to outbuf if outbuf >= next_line.
# Does not clobber anything
.Lcreate_lines:
    addiu next_line, 32
.Lcreate_lines_bumped:
    cache CACHE_CREATE_DIRTY_EXCLUSIVE_D, (15 - 32)(next_line)
    jr $ra
     cache CACHE_CREATE_DIRTY_EXCLUSIVE_D, (15 - 16)(next_line)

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
