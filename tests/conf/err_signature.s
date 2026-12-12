; An import whose declaration does not match the host function's signature.
;! error "import \"libc\".\"write\" is declared as \"ii:i\" but the host function is \"iii:i\""
.import write = "libc"."write" iparams=2 iresults=1
.func f
    enter   0, {}
    hcall   write
    ret
.endfunc
