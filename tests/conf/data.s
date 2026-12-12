; Module data persists across calls on one instance; relocations; host output.
.module data
.import write = "libc"."write" iparams=3 iresults=1
.import print = "cvm"."print_i64" iparams=1

;! call bump() => 1
;! call bump() => 2
;! call bump() => 3
;! call load(&counter) => 3
;! call deref2(&table) => 3
;! call greet() => 3 stdout "hi\n"
;! call show(-5) => ok stdout "-5\n"
;! call show(0x7FFFFFFFFFFFFFFF) => ok stdout "9223372036854775807\n"

.data
.align 8
counter: .quad  0
table:   .quad  counter
hi:      .ascii "hi\n"
.sym     counter export
.sym     table
.sym     hi

.text
.func bump iresults=1
    lga     t0, counter
    ld64    a0, [t0]
    addi    a0, a0, 1
    st64    [t0], a0
    ret
.endfunc

.func load iparams=1 iresults=1
    ld64    a0, [a0]
    ret
.endfunc

.func deref2 iparams=1 iresults=1
    ld64    a0, [a0]
    ld64    a0, [a0]
    ret
.endfunc

.func greet iresults=1
    enter   0, {}
    li      a0, 1
    lga     a1, hi
    li      a2, 3
    hcall   write
    ret
.endfunc

.func show iparams=1
    enter   0, {}
    hcall   print
    ret
.endfunc
