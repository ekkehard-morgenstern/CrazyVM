; An import that the host does not provide.
;! error "unresolved import \"nope\".\"missing\""
.import missing = "nope"."missing"
.func f
    enter   0, {}
    hcall   missing
    ret
.endfunc
