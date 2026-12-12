; FP and vector values across the API boundary, and deterministic results.
.module fp

;! call hyp(3.0, 4.0) => 5.0
;! call fdiv(1.0, 0.0) => inf
;! call fdiv(-1.0, 0.0) => -inf
;! call fdiv(0.0, 0.0) => nan
;! call fdiv(-0.0, 1.0) => -0.0
;! call fdiv_s(1.0f, 3.0f) => 0.333333343f
;! call to_int(-2.9) => -2
;! call to_int(1e300) => 9223372036854775807
;! call to_int(-1e300) => -9223372036854775808
;! call to_int(nan) => 0
;! call from_int(-7) => -7.0
;! call vsum(v128:0x00000004000000030000000200000001) => 10
;! call vdouble(v128:0x00000004000000030000000200000001) => v128:0x00000008000000060000000400000002
;! call both(2.5, 3) => 3, 2.5

.text
.func hyp vparams=2 vresults=1
    fmul.d  v0, v0, v0
    fmadd.d v0, v1, v1, v0
    fsqrt.d v0, v0
    ret
.endfunc

.func fdiv vparams=2 vresults=1
    fdiv.d  v0, v0, v1
    ret
.endfunc

.func fdiv_s vparams=2 vresults=1
    fdiv.s  v0, v0, v1
    ret
.endfunc

.func to_int vparams=1 iresults=1
    cvts.l.d a0, v0
    ret
.endfunc

.func from_int iparams=1 vresults=1
    cvt.d.l v0, a0
    ret
.endfunc

.func vsum vparams=1 iresults=1
    vreduce.add.w a0, v0
    ret
.endfunc

.func vdouble vparams=1 vresults=1
    vadd.w  v0, v0, v0
    ret
.endfunc

; one integer and one FP result
.func both iparams=1 vparams=1 iresults=1 vresults=1
    ret
.endfunc
