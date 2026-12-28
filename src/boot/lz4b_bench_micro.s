    .section .text.lz4b_bench_micro
    .set noat
    .set noreorder

    .p2align 5
    .globl micro_nop
micro_nop:                                 # (ptr, loops), 16 operations per loop
1:
    nop
    nop
    nop
    nop
    nop
    nop
    nop
    nop
    nop
    nop
    nop
    nop
    nop
    nop
    nop
    nop
    addiu $a1, -1
    bgtz $a1, 1b
     addiu $a0, 0
    jr $ra
     nop

    .p2align 5
    .globl micro_check
micro_check:                                 # (ptr, loops), 16 operations per loop
    move $t9, $ra
    addiu $t3, $a0, 64
1:
    subu $t2, $a0, $t3
    bgezal $t2, 1b
     nop
    subu $t2, $a0, $t3
    bgezal $t2, 1b
     nop
    subu $t2, $a0, $t3
    bgezal $t2, 1b
     nop
    subu $t2, $a0, $t3
    bgezal $t2, 1b
     nop
    subu $t2, $a0, $t3
    bgezal $t2, 1b
     nop
    subu $t2, $a0, $t3
    bgezal $t2, 1b
     nop
    subu $t2, $a0, $t3
    bgezal $t2, 1b
     nop
    subu $t2, $a0, $t3
    bgezal $t2, 1b
     nop
    subu $t2, $a0, $t3
    bgezal $t2, 1b
     nop
    subu $t2, $a0, $t3
    bgezal $t2, 1b
     nop
    subu $t2, $a0, $t3
    bgezal $t2, 1b
     nop
    subu $t2, $a0, $t3
    bgezal $t2, 1b
     nop
    subu $t2, $a0, $t3
    bgezal $t2, 1b
     nop
    subu $t2, $a0, $t3
    bgezal $t2, 1b
     nop
    subu $t2, $a0, $t3
    bgezal $t2, 1b
     nop
    subu $t2, $a0, $t3
    bgezal $t2, 1b
     nop
    addiu $a1, -1
    bgtz $a1, 1b
     addiu $a0, 0
    jr $t9
     nop

    .p2align 5
    .globl micro_create_same
micro_create_same:                                 # (ptr, loops), 16 operations per loop
1:
    cache 0x0D, 0($a0)
    cache 0x0D, 0($a0)
    cache 0x0D, 0($a0)
    cache 0x0D, 0($a0)
    cache 0x0D, 0($a0)
    cache 0x0D, 0($a0)
    cache 0x0D, 0($a0)
    cache 0x0D, 0($a0)
    cache 0x0D, 0($a0)
    cache 0x0D, 0($a0)
    cache 0x0D, 0($a0)
    cache 0x0D, 0($a0)
    cache 0x0D, 0($a0)
    cache 0x0D, 0($a0)
    cache 0x0D, 0($a0)
    cache 0x0D, 0($a0)
    addiu $a1, -1
    bgtz $a1, 1b
     addiu $a0, 0
    jr $ra
     nop

    .p2align 5
    .globl micro_create
micro_create:                                 # (ptr, loops), 16 operations per loop
1:
    cache 0x0D, 0($a0)
    cache 0x0D, 16($a0)
    cache 0x0D, 32($a0)
    cache 0x0D, 48($a0)
    cache 0x0D, 64($a0)
    cache 0x0D, 80($a0)
    cache 0x0D, 96($a0)
    cache 0x0D, 112($a0)
    cache 0x0D, 128($a0)
    cache 0x0D, 144($a0)
    cache 0x0D, 160($a0)
    cache 0x0D, 176($a0)
    cache 0x0D, 192($a0)
    cache 0x0D, 208($a0)
    cache 0x0D, 224($a0)
    cache 0x0D, 240($a0)
    addiu $a1, -1
    bgtz $a1, 1b
     addiu $a0, 256
    jr $ra
     nop

    .p2align 5
    .globl micro_store
micro_store:                                 # (ptr, loops), 16 operations per loop
1:
    sw $zero, 0($a0)
    sw $zero, 16($a0)
    sw $zero, 32($a0)
    sw $zero, 48($a0)
    sw $zero, 64($a0)
    sw $zero, 80($a0)
    sw $zero, 96($a0)
    sw $zero, 112($a0)
    sw $zero, 128($a0)
    sw $zero, 144($a0)
    sw $zero, 160($a0)
    sw $zero, 176($a0)
    sw $zero, 192($a0)
    sw $zero, 208($a0)
    sw $zero, 224($a0)
    sw $zero, 240($a0)
    addiu $a1, -1
    bgtz $a1, 1b
     addiu $a0, 256
    jr $ra
     nop

    .p2align 5
    .globl micro_load
micro_load:                                 # (ptr, loops), 16 operations per loop
1:
    lw $t0, 0($a0)
    lw $t0, 16($a0)
    lw $t0, 32($a0)
    lw $t0, 48($a0)
    lw $t0, 64($a0)
    lw $t0, 80($a0)
    lw $t0, 96($a0)
    lw $t0, 112($a0)
    lw $t0, 128($a0)
    lw $t0, 144($a0)
    lw $t0, 160($a0)
    lw $t0, 176($a0)
    lw $t0, 192($a0)
    lw $t0, 208($a0)
    lw $t0, 224($a0)
    lw $t0, 240($a0)
    addiu $a1, -1
    bgtz $a1, 1b
     addiu $a0, 256
    jr $ra
     nop
