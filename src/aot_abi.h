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
 * aot_abi.h — the contract between translated x86-64 code (cvm2asm output),
 * the assembly stubs (aot_x86_64.S) and the runtime (aot.c).
 *
 * Plain #defines only: included from C and from assembly.
 *
 * Translated code reaches per-thread state through one thread-local block,
 * cvm__aot_tls, at a link-time constant offset from fs (local-exec TLS: the
 * translated object and libcvm.a are linked into the executable). Each
 * entry from the host saves the block and restores it on the way out, so
 * nested entries (host functions calling back into the VM) are independent.
 */
#ifndef CVM_AOT_ABI_H
#define CVM_AOT_ABI_H

#define CVM_AOT_ABI_VERSION 1
#define CVM_AOT_MAGIC       0x41435643u   /* "CVCA" */

/* cvm__aot_tls fields (byte offsets) */
#define TLS_S5      0    /* sandbox: VM s5 (r14) lives here                     */
#define TLS_ALLOCA  8    /* alloca stack pointer (VM address)                   */
#define TLS_STKLO   16   /* ENTER traps STACK_OVERFLOW if sp falls below this   */
#define TLS_CTLLO   24   /* sandbox: the same for the control stack (rsp)       */
#define TLS_SYMS    32   /* uint64_t *: VM address per data symbol (LGA)        */
#define TLS_THREAD  40   /* cvm_thread *                                        */
#define TLS_HOSTSP  48   /* host rsp at entry: service calls run on it          */
#define TLS_VMSP    56   /* rsp inside a service call                           */
#define TLS_ARG     64   /* u32: module word offset of the requesting insn      */
#define TLS_OP      68   /* u32: CVM_SVC_* | flags                              */
#define TLS_TARGET  72   /* entry: native code to call                          */
#define TLS_TMP     80   /* TCALLR / CALLR: the target across the epilogue      */
#define TLS_SIZE    88

/* Service requests (TLS_OP low byte); the trap code goes in bits 8-15. */
#define CVM_SVC_STEP   1   /* execute the instruction with the interpreter      */
#define CVM_SVC_POLL   2   /* auto-poll at a branch target / function entry     */
#define CVM_SVC_HCALL  3   /* host call; the import index is in the instruction */
#define CVM_SVC_TRAP   4   /* raise trap (op >> 8) at the instruction           */
#define CVM_SVC_NOT_ENTERED 0x10000  /* native: sp = rsp + 8 at the request    */

/* cvm_thread layout the stubs rely on (checked in aot.c) */
#define THR_R       0    /* uint64_t r[16]   */
#define THR_V       128  /* cvm_v128 v[16]   */

/* Sandbox: the function table sits just below the region base, reached
 * as gs:[fnref*8 - CVM_AOT_VTB(nfuncs)]; slot 0 (the null fnref) is unused. */
#define CVM_AOT_VTB_ALIGN 65536

#endif
