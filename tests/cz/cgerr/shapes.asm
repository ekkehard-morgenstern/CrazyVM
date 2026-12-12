tests/cz/cgerr/shapes.cz:4:31: warning: conversion from 'uint32' to 'uint8' may lose information
.module shapes

.data
.align 8
msg:
    .quad cz_str0
.align 4
table:
    .byte 1, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0
.align 8
tp:
    .quad table + 4
cz_str0:
    .byte 104, 105, 0

.bss
.align 4
counter:
    .zero 4

.text
.func fib iparams=1 iresults=1
    enter 16, {s0}
    mov s0, a0
    bgei s0, 2, .L0
    mov a0, s0
    ret
.L0:
    addi a0, s0, -1
    sext32 a0, a0
    call fib
    st64 [sp + 0], a0
    addi a0, s0, -2
    sext32 a0, a0
    call fib
    ld64 t0, [sp + 0]
    add a0, t0, a0
    sext32 a0, a0
    ret
.endfunc

.func sum iparams=2 iresults=1
    enter 0, {s0, s1, s2, s3}
    mov s2, a0
    mov s3, a1
    li s1, 0
    li s0, 0
    jmp .L3
.L1:
    ldx64 t0, [s2 + s0<<3]
    add s1, s1, t0
.L2:
    addi s0, s0, 1
    sext32 s0, s0
    poll
.L3:
    blt s0, s3, .L1
.L4:
    mov a0, s1
    ret
.endfunc

.func lo iparams=1 iresults=1
    enter 0, {s0}
    mov s0, a0
    andi t0, s0, 255
    zext8 a0, t0
    ret
.endfunc

.func pick iparams=1 iresults=1
    enter 0, {s0}
    mov s0, a0
    jmpt s0, [.L5, .L6, .L7, .L8]
    jmp .L9
.L5:
    li a0, 10
    ret
.L6:
    li a0, 20
    ret
.L7:
    li a0, 30
    ret
.L8:
    li a0, 40
    ret
.L9:
    li a0, 0
    ret
.L10:
    ret
.endfunc

.func many iparams=8 iresults=1 stackargs=16
    enter 16, {s0, s1, s2, s3, s4, s5}
    mov s0, a0
    mov s1, a1
    mov s2, a2
    mov s3, a3
    mov s4, a4
    mov s5, a5
    argp t0, 0
    ld64 t1, [t0]
    st32 [sp], t1
    argp t0, 8
    ld64 t1, [t0]
    st32 [sp + 8], t1
    add t0, s0, s1
    sext32 t0, t0
    add t0, t0, s2
    sext32 t0, t0
    add t0, t0, s3
    sext32 t0, t0
    add t0, t0, s4
    sext32 t0, t0
    add t0, t0, s5
    sext32 t0, t0
    ld32s t1, [sp]
    add t0, t0, t1
    sext32 t0, t0
    ld32s t1, [sp + 8]
    add a0, t0, t1
    sext32 a0, a0
    ret
.endfunc

.func call_many iparams=1 iresults=1
    enter 16, {s0}
    mov s0, a0
    li t0, 6
    st64 [sp + 0], t0
    addi t0, s0, 7
    sext32 t0, t0
    st64 [sp + 8], t0
    mov a0, s0
    li a1, 1
    li a2, 2
    li a3, 3
    li a4, 4
    li a5, 5
    call many
    ret
.endfunc

.func next iparams=0 iresults=1
    enter 0, {}
    lga t0, counter
    ld32s t1, [t0]
    addi t1, t1, 1
    sext32 t1, t1
    st32 [t0], t1
    mov a0, t1
    ret
.endfunc
exit 0
