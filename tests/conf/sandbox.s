; The sandbox profile (01 §4.3): a 4 GiB region, 32-bit addresses, guard
; pages, region-relative LGA, index fnrefs, memory growth.
;! profile sandbox
.module sbx
.profile sandbox
.memory 2, 8
.import msize = "cvm"."memory_size" iresults=1
.import grow  = "cvm"."memory_grow" iparams=1 iresults=1
.import heap  = "cvm"."heap_base" iresults=1
.import write = "libc"."write" iparams=3 iresults=1

; layout: the data segment starts at 64 KiB; 2 pages are committed
;! call get_msize() => 131072
;! call get_heap() => 0x10030
;! call addr_of_value() => 0x10000
;! call deref_ptr() => 0x1122334455667788
;! call ptr_slot() => 0x10000
; only the low 32 bits of an address count
;! call high_bits(0xDEADBEEF00000000) => 0x1122334455667788
;! call high_bits(0xFFFFFFFF00000000) => 0x1122334455667788
;! call wrap() => 0x1122334455667788
; faults: null page, past the committed memory, below the data stack
;! call null_load() => trap MEM_FAULT at 1
;! call null_store() => trap MEM_FAULT at 2
;! call beyond() => trap MEM_FAULT at 2
;! call below_stack() => trap MEM_FAULT at 4
;! call top_of_region() => trap MEM_FAULT at 1
;! call deep() => trap STACK_OVERFLOW
; growth up to .memory's maximum of 8 pages
;! call grow_and_use(1) => 79
;! call get_msize() => 196608
;! call dogrow(100) => -1
;! call dogrow(5) => 3
;! call dogrow(1) => -1
;! call dogrow(0) => 8
; function references are table index + 1, checked against the table
;! call lfn_second() => 2
;! call callr_(1) => 11
;! call callr_(2) => 22
;! call callr_(0) => trap BAD_FNREF
;! call callr_(1000) => trap BAD_FNREF
;! call callr_(-1) => trap BAD_FNREF
;! call callr_(0x100000002) => trap BAD_FNREF
;! call fnref_slot() => 2
;! call call_slot() => 22
; block operations may not wrap around the region
;! call mfill_wrap() => trap MEM_FAULT at 5
;! call mcopy_huge() => trap MEM_FAULT
;! call mfill_tail() => trap MEM_FAULT
;! call mcopy_ok() => 0x1122334455667788
;! call self_copy() => trap MEM_FAULT at 4
; stacks are inside the region
;! call sp_high() => 0
;! call alloca_high() => 0
;! call alloca_rw(5) => 5
; atomics and wait/notify on region memory
;! call wait_mismatch() => 1
;! call wait_timeout() => 2
;! call wait_null() => trap MEM_FAULT
;! call notify_() => 0
;! call atomic_add(5) => 0x1122334455667788
;! call atomic_add(0) => 0x112233445566778D
; host functions see region memory, and nothing else
;! call say() => 10 stdout "sandboxed\n"
;! call say_at(0) => -1
;! call say_at(0xFFFFFFF8) => -1
;! call say_at(0x20000) => 10 stdout "M\0\0\0\0\0\0\0\0\0"

.data
.align 16
value:  .quad  0x1122334455667788
ptr:    .quad  value
fns:    .fnref second
msg:    .ascii "sandboxed\n"
.sym    value export
.sym    ptr
.sym    fns
.sym    msg

.text
.func first iresults=1
    li      a0, 11
    ret
.endfunc

.func second iresults=1
    li      a0, 22
    ret
.endfunc

.func get_msize iresults=1
    enter   0, {}
    hcall   msize
    ret
.endfunc

.func get_heap iresults=1
    enter   0, {}
    hcall   heap
    ret
.endfunc

.func dogrow iparams=1 iresults=1
    enter   0, {}
    hcall   grow
    ret
.endfunc

.func addr_of_value iresults=1
    lga     a0, value
    ret
.endfunc

.func deref_ptr iresults=1
    lga     t0, ptr
    ld64    t0, [t0]
    ld64    a0, [t0]
    ret
.endfunc

.func ptr_slot iresults=1
    lga     t0, ptr
    ld64    a0, [t0]
    ret
.endfunc

.func high_bits iparams=1 iresults=1
    lga     t0, value
    add     a0, a0, t0
    ld64    a0, [a0]
    ret
.endfunc

; (0xFFFFFFFF + 0x10001) mod 2^32 = 0x10000
.func wrap iresults=1
    li      t0, 0xFFFFFFFF
    li      t1, 0x10001
    ldx64   a0, [t0 + t1<<0]
    ret
.endfunc

.func null_load iresults=1
    li      a0, 0
    ld64    a0, [a0]
    ret
.endfunc

.func null_store
    li      t0, 8
    li      t1, 1
    st64    [t0], t1
    ret
.endfunc

.func beyond iresults=1
    enter   0, {}
    hcall   msize
    ld8u    a0, [a0]
    ret
.endfunc

; the default data stack is 1 MiB; below it is a guard page
.func below_stack iresults=1
    mov     t0, sp
    li      t1, 0x100008
    sub     t0, t0, t1
    ld64    a0, [t0]
    ret
.endfunc

.func top_of_region iresults=1
    li      t0, -8
    ld64    a0, [t0]
    ret
.endfunc

.func deep
    enter   4096, {}
    call    deep
    ret
.endfunc

; grow by n pages, store into the first new page, return value + old pages
.func grow_and_use iparams=1 iresults=1
    enter   0, {s0}
    hcall   grow
    mov     s0, a0
    shli    t0, s0, 16
    li      t1, 77
    st64    [t0], t1
    ld64    a0, [t0]
    add     a0, a0, s0
    ret
.endfunc

.func lfn_second iresults=1
    lfn     a0, second
    ret
.endfunc

.func callr_ iparams=1 iresults=1
    enter   0, {}
    callr   a0
    ret
.endfunc

.func fnref_slot iresults=1
    lga     t0, fns
    ld64    a0, [t0]
    ret
.endfunc

.func call_slot iresults=1
    enter   0, {}
    lga     t0, fns
    ld64    t0, [t0]
    callr   t0
    ret
.endfunc

.func mfill_wrap
    li      t0, 0xFFFFFFF0
    li      t1, 0
    li      t2, 32
    mfill   t0, t1, t2
    ret
.endfunc

.func mcopy_huge
    lga     t0, value
    lga     t1, ptr
    li      t2, 0x200000000
    mcopy   t0, t1, t2
    ret
.endfunc

; runs into the uncommitted page after the heap
.func mfill_tail
    enter   0, {}
    hcall   msize
    addi    a0, a0, -8
    li      t1, 0
    li      t2, 16
    mfill   a0, t1, t2
    ret
.endfunc

; a copy onto itself must touch the range too (memmove would skip it)
.func self_copy
    enter   0, {}
    hcall   msize
    addi    a0, a0, -8
    li      t2, 16
    mcopy   a0, a0, t2
    ret
.endfunc

.func mcopy_ok iresults=1
    enter   0, {}
    hcall   heap
    lga     t1, value
    li      t2, 8
    mcopy   a0, t1, t2
    ld64    a0, [a0]
    ret
.endfunc

.func sp_high iresults=1
    mov     a0, sp
    shri    a0, a0, 32
    ret
.endfunc

.func alloca_high iresults=1
    enter   0, {}
    li      t0, 64
    alloca  a0, t0
    shri    a0, a0, 32
    ret
.endfunc

.func alloca_rw iparams=1 iresults=1
    enter   0, {}
    li      t0, 64
    alloca  t1, t0
    st64    [t1 + 56], a0
    ld64    a0, [t1 + 56]
    ret
.endfunc

.func wait_mismatch iresults=1
    lga     t0, value
    li      t1, 0
    li      t2, 0
    wait    a0, [t0], t1, t2
    ret
.endfunc

.func wait_timeout iresults=1
    enter   0, {}
    hcall   heap
    addi    a0, a0, 16              ; heap_base itself was written by mcopy_ok
    li      t1, 0
    li      t2, 1000
    wait    a0, [a0], t1, t2
    ret
.endfunc

.func wait_null iresults=1
    li      t0, 0
    li      t1, 0
    li      t2, 1000
    wait    a0, [t0], t1, t2
    ret
.endfunc

.func notify_ iresults=1
    lga     t0, value
    li      t1, 1
    notify  a0, [t0], t1
    ret
.endfunc

.func atomic_add iparams=1 iresults=1
    lga     t0, value
    aadd.l  a0, [t0], a0
    ret
.endfunc

.func say iresults=1
    enter   0, {}
    li      a0, 1
    lga     a1, msg
    li      a2, 10
    hcall   write
    ret
.endfunc

.func say_at iparams=1 iresults=1
    enter   0, {}
    mov     a1, a0
    li      a0, 1
    li      a2, 10
    hcall   write
    ret
.endfunc
