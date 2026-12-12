; Forced auto-poll (cvm_config.force_auto_poll): an endless loop without any
; POLL instruction still stops when the host interrupts.
.module autopoll
.import intr = "test"."interrupt"

;! auto_poll
;! call forever() => trap INTERRUPTED
;! call spin(100000) => 100000

.text
.func forever
    enter   0, {}
    hcall   intr
.l:
    j       .l
.endfunc

.func spin iparams=1 iresults=1
    li      t0, 0
.l:
    addi    t0, t0, 1
    blt     t0, a0, .l
    mov     a0, t0
    ret
.endfunc
