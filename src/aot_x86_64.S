/*
    CrazyVM - A VM that doesn't want to be a VM
    Copyright (C) 2026  Ekkehard Morgenstern

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <https://www.gnu.org/licenses/>.

    CONTACT INFO:
        E-Mail: ekkehard@ekkehardmorgenstern.de
        Mail: Ekkehard Morgenstern, Mozartstr. 1, D-76744 Woerth am Rhein,
              Germany, Europe
*/

/*
 * aot_x86_64.S — entry and service stubs for translated code (aot.c).
 *
 * VM register mapping (05 §2.1 / §2.2):
 *   r0-r5 = rdi rsi rdx rcx r8 r9, r6-r8 = rax r10 r11,
 *   r9-r13 = rbx rbp r12 r13 r14,
 *   native:  r14 = r15, sp = rsp (the VM data stack)
 *   sandbox: r14 = TLS_S5, sp = r15 (region offset), rsp = control stack
 */
#if defined(__x86_64__) && defined(__linux__)
#include "aot_abi.h"

#define TL(off) fs:[cvm__aot_tls@tpoff + off]

        .intel_syntax noprefix
        .text

/* Store VM registers rdi..r14 (not rax) into the thread at rax. */
.macro STORE_COMMON
        mov [rax + 0], rdi
        mov [rax + 8], rsi
        mov [rax + 16], rdx
        mov [rax + 24], rcx
        mov [rax + 32], r8
        mov [rax + 40], r9
        mov [rax + 56], r10
        mov [rax + 64], r11
        mov [rax + 72], rbx
        mov [rax + 80], rbp
        mov [rax + 88], r12
        mov [rax + 96], r13
        mov [rax + 104], r14
.endm

.macro LOAD_COMMON
        mov rdi, [rax + 0]
        mov rsi, [rax + 8]
        mov rdx, [rax + 16]
        mov rcx, [rax + 24]
        mov r8, [rax + 32]
        mov r9, [rax + 40]
        mov r10, [rax + 56]
        mov r11, [rax + 64]
        mov rbx, [rax + 72]
        mov rbp, [rax + 80]
        mov r12, [rax + 88]
        mov r13, [rax + 96]
        mov r14, [rax + 104]
.endm

.macro STORE_V
        .irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
        movdqu [rax + THR_V + 16*\i], xmm\i
        .endr
.endm

.macro LOAD_V
        .irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
        movdqu xmm\i, [rax + THR_V + 16*\i]
        .endr
.endm

/* void cvm__aot_enter_{nat,sbx}(uint64_t vmsp)
 * Saves the host's callee-saved registers, switches rsp to vmsp, loads
 * the VM registers from the thread, calls TLS_TARGET, stores the VM
 * registers back and returns to the host. Traps never come back here:
 * they siglongjmp to cvm__aot_run, which restores everything. */
.macro ENTER sbx
        push rbx
        push rbp
        push r12
        push r13
        push r14
        push r15
        sub rsp, 8
        mov TL(TLS_HOSTSP), rsp
        mov rsp, rdi
        mov rax, TL(TLS_THREAD)
        LOAD_V
        LOAD_COMMON
.if \sbx
        mov r15, [rax + 120]
.else
        mov r15, [rax + 112]
.endif
        mov rax, [rax + 48]
        call qword ptr TL(TLS_TARGET)
        mov TL(TLS_TMP), rax
        mov rax, TL(TLS_THREAD)
        STORE_COMMON
.if !\sbx
        mov [rax + 112], r15
.endif
        STORE_V
        mov rcx, TL(TLS_TMP)
        mov [rax + 48], rcx
        mov rsp, TL(TLS_HOSTSP)
        add rsp, 8
        pop r15
        pop r14
        pop r13
        pop r12
        pop rbp
        pop rbx
        ret
.endm

/* Service call: TLS_ARG / TLS_OP say what. Stores every VM register in
 * the thread, runs cvm__aot_service on the host stack, reloads them. */
.macro SVC sbx
        mov [rsp - 8], rax
        mov rax, TL(TLS_THREAD)
        STORE_COMMON
.if \sbx
        mov [rax + 120], r15
.else
        mov [rax + 112], r15
        lea rcx, [rsp + 8]                  /* VM sp at the request */
        mov [rax + 120], rcx
.endif
        mov rcx, [rsp - 8]
        mov [rax + 48], rcx
        STORE_V
        mov TL(TLS_VMSP), rsp
        mov rsp, TL(TLS_HOSTSP)
        and rsp, -16
        call cvm__aot_service
        mov rsp, TL(TLS_VMSP)
        mov rax, TL(TLS_THREAD)
        LOAD_V
        LOAD_COMMON
.if !\sbx
        mov r15, [rax + 112]
.endif
        mov rax, [rax + 48]
        ret
.endm

        .globl cvm__aot_enter_nat
        .type cvm__aot_enter_nat, @function
cvm__aot_enter_nat:
        ENTER 0
        .size cvm__aot_enter_nat, . - cvm__aot_enter_nat

        .globl cvm__aot_enter_sbx
        .type cvm__aot_enter_sbx, @function
cvm__aot_enter_sbx:
        ENTER 1
        .size cvm__aot_enter_sbx, . - cvm__aot_enter_sbx

        .globl cvm__aot_svc_nat
        .type cvm__aot_svc_nat, @function
cvm__aot_svc_nat:
        SVC 0
        .size cvm__aot_svc_nat, . - cvm__aot_svc_nat

        .globl cvm__aot_svc_sbx
        .type cvm__aot_svc_sbx, @function
cvm__aot_svc_sbx:
        SVC 1
        .size cvm__aot_svc_sbx, . - cvm__aot_svc_sbx

#endif
        .section .note.GNU-stack,"",@progbits
