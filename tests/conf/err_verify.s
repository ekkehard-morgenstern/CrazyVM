; Code that assembles but fails verification: s0 written without ENTER.
;! error "verification failed: function 'bad' +0000"
.func bad
    li      s0, 1
    ret
.endfunc
