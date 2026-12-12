; Every trap code (01 §8), and that a thread is usable again afterwards.
.module traps
.import fail = "test"."fail" iparams=1
.import intr = "test"."interrupt"

;! call t_unreachable() => trap UNREACHABLE
;! call t_user() => trap USER 77
;! call t_div(1, 0) => trap DIV_ZERO
;! call t_rem(1, 0) => trap DIV_ZERO
;! call t_div(-9223372036854775808, -1) => -9223372036854775808
;! call t_rem(-9223372036854775808, -1) => 0
;! call t_deep() => trap STACK_OVERFLOW
;! call t_callr(0) => trap BAD_FNREF
;! call t_callr(@t_seven) => 7
;! call t_overflow(0x7FFFFFFFFFFFFFFF, 1) => trap OVERFLOW
;! call t_overflow(1, 2) => 3
;! call t_bounds(3, 3) => trap BOUNDS
;! call t_bounds(-1, 10) => trap BOUNDS
;! call t_bounds(9, 10) => 9
;! call t_bounds(0, 0) => trap BOUNDS
;! call t_misaligned(&buf) => trap MISALIGNED_ATOMIC
;! call t_interrupt() => trap INTERRUPTED
;! call t_interrupt_once() => 1
;! call t_host(7) => trap HOST 7
;! call t_brk() => trap BREAK 5
;! call t_div(10, 3) => 3

.bss
.align 16
buf:    .zero 64
.sym    buf

.text
.func t_unreachable
    unreachable
.endfunc

.func t_user
    trap    77
.endfunc

.func t_div iparams=2 iresults=1
    div     a0, a0, a1
    ret
.endfunc

.func t_rem iparams=2 iresults=1
    rem     a0, a0, a1
    ret
.endfunc

.func t_deep
    enter   64, {}
    call    t_deep
    ret
.endfunc

.func t_seven iresults=1
    li      a0, 7
    ret
.endfunc

.func t_callr iparams=1 iresults=1
    enter   0, {}
    callr   a0
    ret
.endfunc

.func t_overflow iparams=2 iresults=1
    addt    a0, a0, a1
    ret
.endfunc

.func t_bounds iparams=2 iresults=1
    chk     a0, a1
    ret
.endfunc

.func t_misaligned iparams=1 iresults=1
    addi    a0, a0, 1
    ald.w   a0, [a0]
    ret
.endfunc

; the host arms the poll; the next POLL traps
.func t_interrupt iresults=1
    enter   0, {}
    hcall   intr
    poll
    li      a0, 1
    ret
.endfunc

; ...and the trap consumed it: this POLL passes
.func t_interrupt_once iresults=1
    poll
    li      a0, 1
    ret
.endfunc

.func t_host iparams=1
    enter   0, {}
    hcall   fail
    ret
.endfunc

.func t_brk
    brk     5
    ret
.endfunc
