; Calling convention through the embedding API (01 §6): register and stack
; arguments, results, tail calls, re-entrant calls through a host function.
.module calls
.import apply = "test"."apply" iparams=2 iresults=1

;! call add8(1, 2, 3, 4, 5, 6, 7, 8) => 36
;! call sub78(0, 0, 0, 0, 0, 0, 50, 8) => 42
;! call vec10(1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.5, 10.25) => 55.75
;! call mixed(1, 2, 3, 4, 5, 6, 100, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, v128:0x00000000000000030000000000000002) => 105
;! call caller() => 42
;! call countdown(1000000) => 0
;! call divmod(17, 5) => 3, 2
;! call via_host(@double, 21) => 63
;! call via_host(@boom, 1) => trap HOST 1002
;! call double(4) => 8

.text
; 8 integer arguments: a0..a5, then [argp+0], [argp+8]
.func add8 iparams=8 iresults=1 stackargs=16
    add     a0, a0, a1
    add     a0, a0, a2
    add     a0, a0, a3
    add     a0, a0, a4
    add     a0, a0, a5
    argp    t0, 0
    ld64    t1, [t0]
    ld64    t2, [t0 + 8]
    add     a0, a0, t1
    add     a0, a0, t2
    ret
.endfunc

.func sub78 iparams=8 iresults=1 stackargs=16
    argp    t0, 0
    ld64    t1, [t0]
    ld64    t2, [t0 + 8]
    sub     a0, t1, t2
    ret
.endfunc

; 10 doubles: v0..v7, then [argp+0], [argp+8]
.func vec10 vparams=10 vresults=1 stackargs=16
    fadd.d  v0, v0, v1
    fadd.d  v0, v0, v2
    fadd.d  v0, v0, v3
    fadd.d  v0, v0, v4
    fadd.d  v0, v0, v5
    fadd.d  v0, v0, v6
    fadd.d  v0, v0, v7
    argp    t0, 0
    fld.d   v8, [t0]
    fadd.d  v0, v0, v8
    fld.d   v8, [t0 + 8]
    fadd.d  v0, v0, v8
    ret
.endfunc

; 7 integers and 9 vectors: the 7th integer at [argp+0], the v128 aligned at [argp+16]
.func mixed iparams=7 vparams=9 iresults=1 stackargs=32
    argp    t0, 0
    ld64    a0, [t0]
    vld     v8, [t0 + 16]
    vextract.l t1, v8, 0
    vextract.l t2, v8, 1
    add     a0, a0, t1
    add     a0, a0, t2
    ret
.endfunc

; a VM caller passing stack arguments in its own frame
.func caller iresults=1
    enter   16, {}
    li      t0, 50
    st64    [sp], t0
    li      t0, 8
    st64    [sp + 8], t0
    call    sub78
    ret
.endfunc

.func countdown iparams=1 iresults=1
    bz      a0, .done
    addi    a0, a0, -1
    tcall   countdown
.done:
    ret
.endfunc

; two results in a0, a1
.func divmod iparams=2 iresults=2
    divu    t0, a0, a1
    remu    a1, a0, a1
    mov     a0, t0
    ret
.endfunc

.func double iparams=1 iresults=1
    add     a0, a0, a0
    ret
.endfunc

.func boom iparams=1 iresults=1
    li      t0, 0
    div     a0, a0, t0
    ret
.endfunc

; f(x) + x, where the host calls f back through cvm_call_ref
.func via_host iparams=2 iresults=1
    enter   0, {s0}
    mov     s0, a1
    hcall   apply
    add     a0, a0, s0
    ret
.endfunc
