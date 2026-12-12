; Small tier-0 benchmarks: cvm-run -t -f NAME tests/bench/bench.s ARG
;! call fib(20) => 6765
;! call loop(0) => 0
;! call loop(1000) => 790752
;! call sieve(100) => 25
;! call sieve(1000000) => 78498
.module bench

.bss
flags:    .zero 10000000

.text
; u64 fib(u64 n): recursive, call-heavy
.func fib export iparams=1 iresults=1
    blti    a0, 2, .base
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

; u64 loop(u64 n): tight ALU loop
.func loop export iparams=1 iresults=1
    li      t0, 0
    li      t1, 0
    bz      a0, .done
.l:
    mul     t2, t1, t1
    xor     t0, t0, t2
    add     t0, t0, t1
    addi    t1, t1, 1
    blt     t1, a0, .l
.done:
    mov     a0, t0
    ret
.endfunc

; u64 sieve(u64 n): number of primes below n (n <= 10^7), byte array
.func sieve export iparams=1 iresults=1
    lga     t0, flags
    li      t2, 0
    mfill   t0, t2, a0
    li      a1, 0                   ; count
    li      a3, 1
    li      t1, 2                   ; i
.outer:
    bgeu    t1, a0, .done
    ldx8u   t2, [t0 + t1]
    bnz     t2, .next
    addi    a1, a1, 1
    mul     t2, t1, t1              ; j = i*i
.inner:
    bgeu    t2, a0, .next
    stx8    [t0 + t2], a3
    add     t2, t2, t1
    j       .inner
.next:
    addi    t1, t1, 1
    j       .outer
.done:
    mov     a0, a1
    ret
.endfunc
