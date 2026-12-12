; Source that does not assemble.
;! error "err_asm.s:4:"
.func f
    frobnicate a0
    ret
.endfunc
