##############################################
#  LZ4T - Fast decompressor in assembly
#  Written by aglab2 inspired by Rasky LZ4 and devwizard YAZ0
##############################################

# NOTE: to optimize for speed, this decompressor can write up to 8 bytes
# after the end of the output buffer. The outut buffer must have been sized
# accordingly to accomodate for this.

# NOTE: output cache lines are allocated with 'Create Dirty Exclusive' so they
# are not fetched from RDRAM just to be overwritten. This makes the line contents
# undefined until they are written, so it is only done for the lines that are fully
# inside of the output buffer and were not written to yet. Everything that writes to
# outbuf must either call .Lcreate_line when outbuf >= next_line or fix next_line after.

#define inbuf       $s0
#define nibbles     $s1
#define outbuf      $s2
#define match_combo_mask $s3
#define len         $s4
#define next_line   $s5     /* first output line that is not in cache yet, minus 7 */
#define match_min   $s6
#define v0_st       $s7
#define last_line   $s8     /* end of the last line that can be created, minus 7 */

#define dma_ptr     $v0

#define shift       $t9
#define match_len   $t7
#define match_off   $t6
#define match_combo $t5
#define off_nibble  $t4
#define match_lim   $t3

#define DMA_CTX     0x10

#define CACHE_CREATE_DIRTY_EXCLUSIVE_D 0x0D

    .section .text.lz4t_unpack_fast
	.p2align 5
    .globl lz4t_unpack_fast 
    .func lz4t_unpack_fast
    .set noat
    .set noreorder

lz4t_unpack_fast:
    addiu $sp, $sp, -0x40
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

    lw nibbles, 12($a0)
    lw $t0, 4($a0)                              # decompressed size
    lbu match_combo_mask, 8($a0)
    lbu match_min, 9($a0)
    sll match_combo_mask, 28
    move outbuf, $a1

    li $t1, -16
    addiu next_line, outbuf, 15                 # first line that starts inside of the output
    and next_line, $t1
    addiu next_line, -7
    addu last_line, outbuf, $t0                 # line that has the end of the output is not created
    and last_line, $t1
    addiu last_line, -7

    move dma_ptr, $a0
    addiu inbuf, $a0, 16

.Lloop:
    subu $t0, inbuf, dma_ptr                    # check if we need to wait for dma
    bgezal $t0, .Ldma_wait                      # if inbuf >= dma_ptr, wait for dma
     srl len, nibbles, 28

    bnez nibbles, .Lprocess_nibbles
     li match_lim, 7

.Lload_nibbles:
    lwl nibbles, 0(inbuf)
    lwr nibbles, 3(inbuf)
    addiu inbuf, 4
    beqz nibbles, .Lend
     srl len, nibbles, 28

.Lprocess_nibbles:
    bgez nibbles, .Lmatches
     andi len, 7                                # no effect on matches, highest bit is 0

.Lliterals:
    beqz len, .Llarge_literals
     subu $t2, outbuf, next_line

.Lsmall_literal:
    ldl $t0, 0(inbuf)
    ldr $t0, 7(inbuf)
    bgezal $t2, .Lcreate_line
     addu inbuf, len
    sdl $t0, 0(outbuf)
    sdr $t0, 7(outbuf)
    sll nibbles, 4
    beq len, match_lim, .Lloop
     addu outbuf, len

.Lmatches_ex:
    subu $t0, inbuf, dma_ptr                    # check if we need to wait for dma
    bgezal $t0, .Ldma_wait                      # if inbuf >= dma_ptr, wait for dma
     srl len, nibbles, 28

    bnez nibbles, .Lmatches
     li match_lim, 15

.Lload_nibbles2:
    lwl nibbles, 0(inbuf)
    lwr nibbles, 3(inbuf)
    addiu inbuf, 4
    beqz nibbles, .Lend
     srl len, nibbles, 28

.Lmatches:
    lwl match_combo, 0(inbuf)
    lwr match_combo, 3(inbuf)
    addiu inbuf, 2
    srl match_off, match_combo, 16

    beqz match_combo_mask, .Lfull_offset
     sll nibbles, 4
    srl nibbles, 4
    and off_nibble, match_combo, match_combo_mask
    or nibbles, off_nibble
    andi match_off, 0xfff
.Lfull_offset:

    bne len, match_lim, .Lmatch
     addu match_len, len, match_min

    # len is sign extended match_combo[8:15]
    sll match_combo, 16
    sra len, match_combo, 24
    addiu inbuf, 1
    bltzal len, .Lread_large_amount
     andi len, 0x7f

    addu match_len, len

.Lmatch:                                        # match_off is 'offset - 1'
    sltiu $t0, match_off, 7
    bnez $t0, .Lmatch_near                      # 8-byte copy is always fine for offsets >= 8
     subu v0_st, outbuf, match_off              # calculate start of match, plus 1

.Lmatch8_loop:                                  # 8-byte copy loop
    subu $t2, outbuf, next_line
    bgezal $t2, .Lcreate_line
     ldl $t0, -1(v0_st)                         # load 8 bytes
    ldr $t0, 6(v0_st)
    addiu v0_st, 8
    sdl $t0, 0(outbuf)                          # store 8 bytes
    sdr $t0, 7(outbuf)
    addiu match_len, -8
    bgtz match_len, .Lmatch8_loop               # check we went past match_len
     addiu outbuf, 8
    b .Lloop                                    # jump to main loop
     addu outbuf, match_len                     # adjust pointer remove extra bytes

.Lmatch_near:                                   # offset is 1-7
    slt $t0, match_off, match_len
    beqz $t0, .Lmatch8_loop                     # match does not overlap with itself
     li $t2, 1
    beqz match_off, .Lfill_offset1
     lbu $t0, -1(v0_st)
    beq match_off, $t2, .Lfill_offset2
     lbu $t1, 0(v0_st)
    li $t2, 3
    beq match_off, $t2, .Lfill_offset4
     lwl $t0, -1(v0_st)

.Lmatch1_loop:                                  # 1-byte copy loop, offsets 3, 5, 6, 7
    lbu $t0, -1(v0_st)                          # load 1 byte
    addiu v0_st, 1
    sb $t0, 0(outbuf)                           # store 1 byte
    addiu match_len, -1
    bgtz match_len, .Lmatch1_loop               # check we went past match_len
     addiu outbuf, 1

    addiu $t0, outbuf, 15                       # lines were not created in the loop above, skip them
    li $t1, -16
    and $t0, $t1
    addiu $t0, -7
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
    sll $t0, 8
    or $t0, $t1
.Lfill_pattern2:
    sll $t1, $t0, 16
    b .Lfill_pattern4
     or $t0, $t1
.Lfill_offset4:
    lwr $t0, 2(v0_st)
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

    move v0_st, inbuf                           # store start of literals into v0_st
    addiu len, 22
    addu inbuf, len                             # advance inbuf to end of literals
.Lcopy_lit:
    subu $t0, v0_st, dma_ptr                    # check if all the literals have been DMA'd
    bgezal $t0, .Ldma_wait                      # if not, wait for DMA
     addiu len, -8
    subu $t2, outbuf, next_line
    bgezal $t2, .Lcreate_line
     addiu v0_st, 8
    ldl $t0, -8(v0_st)                          # load 8 bytes of literals
    ldr $t0, -1(v0_st)
    sdl $t0, 0(outbuf)                          # store 8 bytes of literals
    sdr $t0, 7(outbuf)
    bgtz len, .Lcopy_lit                        # check if we went past the end of literals
     addiu outbuf, 8
    addu outbuf, len                            # adjust outbuf to roll back extra copied bytes

    b .Lmatches_ex
     sll nibbles, 4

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
     addiu $sp, $sp, 0x40

# Updates dma_ptr, clobbers all temporary registers
.Ldma_wait:
    j dma_async_ctx_read
     lw $a0, DMA_CTX($sp)

# Must be called before 8 bytes are written to outbuf if outbuf >= next_line.
# Clobbers only $a1
.Lcreate_line:
    slt $a1, next_line, last_line
    beqz $a1, .Lcreate_line_skip
     addiu next_line, 16
    cache CACHE_CREATE_DIRTY_EXCLUSIVE_D, (7 - 16)(next_line)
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
