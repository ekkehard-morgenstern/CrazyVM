; The worked examples from 07-assembly-language.md, as one module.
;
; Expectations for cvm-test (see tools/cvm-test.c):
;! call main() => 0 stdout "Hello, CrazyVM!\n"
;! call fib(0) => 0
;! call fib(1) => 1
;! call fib(20) => 6765
;! call fib(25) => 75025
;! call sum("\x01\0\0\0\0\0\0\0\x02\0\0\0\0\0\0\0\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF", 3) => 2
;! call sum(&table, 0) => 0
;! call classify(0) => 100
;! call classify(1) => 200
;! call classify(2) => 300
;! call classify(3) => 200
;! call classify(4) => -1
;! call classify(-1) => -1
;! call strlen("") => 0
;! call strlen("Hello, CrazyVM!") => 15
;! call strlen("0123456789abcdefghijklmnopqrstuvwxyz") => 36
;! call strlen(&msg) => _
;! call lock(&buffer) => ok
;! call unlock(&buffer) => ok
;! call lock(&buffer) => ok
.module   examples
.profile  native
.flags    auto_poll

.import   write = "libc"."write"   iparams=3 iresults=1

.equ      STDOUT, 1

.data
.align 16
msg:      .ascii  "Hello, CrazyVM!\n"
.sym      msg                       ; make it addressable with LGA
table:    .quad   msg               ; data relocation (kind 0)
          .fnref  main              ; function-reference relocation (kind 1)
counter:  .zero   8
pi:       .double 3.141592653589793
.sym      table export
.sym      pi readonly

.bss
.align 64
buffer:   .zero   4096
.sym      buffer

.text
.entry main

.func main export iresults=1
main:
          enter   0, {}
          li      a0, STDOUT
          lga     a1, msg
          li      a2, 16
          hcall   write
          li      a0, 0
          ret
.endfunc

.func fib export iparams=1 iresults=1
fib:
    blti    a0, 2, .base          ; n < 2 -> return n   (shrink-wrapped: no frame yet)
    enter   0, {s0, s1}
    mov     s0, a0
    addi    a0, s0, -1
    call    fib
    mov     s1, a0
    addi    a0, s0, -2
    call    fib
    add     a0, a0, s1
    ret
.base:
    ret
.endfunc

; u64 sum(const u64 *p, u64 n)
.func sum export iparams=2 iresults=1
sum:
    li      t0, 0                   ; acc
    li      t1, 0                   ; i
    bgeu    t1, a1, .done
.loop:
    ldx64   t2, [a0 + t1<<3]
    add     t0, t0, t2
    inc     t1
    poll
    bltu    t1, a1, .loop
.done:
    mov     a0, t0
    ret
.endfunc

; i64 classify(u64 k)
.func classify export iparams=1 iresults=1
classify:
    jmpt    a0, [.k0, .k1, .k2, .k1]     ; k >= 4 falls through to the default case
    li      a0, -1
    ret
.k0: li     a0, 100
    ret
.k1: li     a0, 200
    ret
.k2: li     a0, 300
    ret
.endfunc

; u64 strlen(const char *s)
.func strlen export iparams=1 iresults=1
strlen:
    andi        t0, a0, -16          ; aligned block containing s
    vxor        v1, v1, v1           ; v1 = 0
    vld         v0, [t0]
    vcmpeq.b    v0, v0, v1
    vmovmsk.b   t1, v0               ; bit i set <=> byte i == 0
    andi        t2, a0, 15
    shr         t1, t1, t2           ; discard bytes before s
    bnz         t1, .first
.loop:
    addi        t0, t0, 16
    vld         v0, [t0]
    vcmpeq.b    v0, v0, v1
    vmovmsk.b   t1, v0
    poll
    bz          t1, .loop
    ctz         t1, t1
    add         t0, t0, t1
    sub         a0, t0, a0
    ret
.first:
    ctz         a0, t1
    ret
.endfunc

; void lock(u32 *l)  - 0 = free, 1 = held
.func lock export iparams=1
lock:
.retry:
    li          t0, 0                    ; expected
    li          t1, 1                    ; desired
    acas.w.acq  t0, [a0], t1
    bnz         t0, .contended
    ret
.contended:
    li          t2, -1                   ; no timeout
    wait        t0, [a0], t1, t2         ; sleep while *l == 1
    jmp         .retry
.endfunc

; void unlock(u32 *l)
.func unlock export iparams=1
unlock:
    li          t0, 0
    ast.w.rel   [a0], t0
    li          t1, 1
    notify      t0, [a0], t1
    ret
.endfunc

; A few more forms: literals, FP, sub-ops, pseudo-instructions.
.func misc iparams=1 cold
    enter       32, {}                   ; ldp below reads the frame
    li          a1, 0x123456789ABCDEF0   ; -> li64
    li          a2, -100000000           ; -> li32
    fli.d       v2, 2.5
    fli.s       v3, -0.1
    cvt.d.l     v4, a0
    cvts.w.d    a3, v4
    fround.d.floor v5, v4
    sext32      a4, a0
    popcnt      a5, a0
    sgt         t0, a0, a1               ; -> slt t0, a1, a0
    bgtu        a0, a1, .out             ; -> bltu a1, a0
    vreduce.add.w t1, v0
    vreduce.max.s v6, v0
    vsari.w     v7, v0, 31
    vcvt.itof.w v8, v0
    vli         v9, 0x000102030405060708090A0B0C0D0E0F
    ldp         t1, t2, [sp + 16]
    prefetch.w  [a0 + 64]
    fence.acq
    aadd.l      t0, [a0], a1
    lfn         t2, fib
.out:
    tcall       fib
.endfunc
