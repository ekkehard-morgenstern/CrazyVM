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
 * jit.c — the template JIT for x86-64 (06 §4): the cvm2asm templates
 * (src/x64.c), encoded straight into memory (src/x64asm.c, no assembler
 * text in between) into an image that runs
 * exactly like a linked one (aot.c): same entry stub, service calls, TLS
 * block, traps and fault map. Only the way the code gets into memory
 * differs.
 *
 * The whole module is compiled when the instance is created (all call
 * targets are static, README §3), so calls are direct `call rel32` from
 * the start. The code is placed within ±2 GiB of the runtime, because the
 * templates reach the runtime's poll flag and service stubs rip-relative,
 * and is mapped read+execute once written (never writable and executable
 * at the same time).
 */
#define _GNU_SOURCE
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cvm/aot.h"
#include "aot_abi.h"
#include "runtime_internal.h"
#include "x64.h"
#include "x64asm.h"

#if defined(__x86_64__) && defined(__linux__)
#include <errno.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

typedef struct jit_image {
    cvm_aot_image img;            /* first: what the runtime sees */
    void *mem;
    size_t len;
} jit_image;

void cvm__aot_svc_nat(void);
void cvm__aot_svc_sbx(void);

/* Read+write memory for `size` bytes whose every byte is within reach of
 * a rel32 from [lo, hi) and back. */
static void *near_alloc(size_t size, uintptr_t lo, uintptr_t hi) {
    const uintptr_t reach = (uintptr_t)1 << 31, margin = (uintptr_t)64 << 20, step = (uintptr_t)32 << 20;
    uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE);
    size = (size + page - 1) & ~(page - 1);
    if (size > reach / 2) return NULL;
    uintptr_t win_lo = hi > reach - margin ? hi - (reach - margin) : page;
    uintptr_t win_hi = lo + (reach - margin) - size;               /* highest start */
    /* first below the runtime (where nothing else tends to grow), then above */
    for (int dir = 0; dir < 2; dir++) {
        for (uintptr_t k = 1; k < 64; k++) {
            uintptr_t want = dir == 0 ? (lo > k * step + size ? (lo - k * step - size) & ~(page - 1) : 0)
                                      : (hi + k * step + page - 1) & ~(page - 1);
            if (want < win_lo || want > win_hi) break;
            void *p = mmap((void *)want, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (p == MAP_FAILED) continue;
            if ((uintptr_t)p >= win_lo && (uintptr_t)p <= win_hi) return p;
            munmap(p, size);                       /* an old kernel took it as a hint */
        }
    }
    return NULL;
}

int cvm__jit_compile(const cvm_module *m, int auto_poll, cvm_aot_image **out, char *err, size_t errlen) {
    *out = NULL;
    intptr_t tpoff = cvm__aot_tls_tpoff();
    if (tpoff < INT32_MIN / 2 || tpoff > INT32_MAX / 2) { snprintf(err, errlen, "JIT: the TLS block is out of reach"); return -1; }

    int rc = -1;
    jit_image *ji = NULL;
    void *mem = NULL;
    size_t size = 0, maplen = 0;
    char aerr[200] = "";
    cvm__x64_bin bin;
    memset(&bin, 0, sizeof bin);
    cvm_x64asm *a = cvm__x64asm_new();
    uintptr_t ext[3] = { (uintptr_t)&cvm__aot_poll_any, (uintptr_t)&cvm__aot_svc_nat, (uintptr_t)&cvm__aot_svc_sbx };
    uintptr_t lo = ext[0], hi = ext[0];
    for (int i = 1; i < 3; i++) { if (ext[i] < lo) lo = ext[i]; if (ext[i] > hi) hi = ext[i]; }
    if (!a) { snprintf(err, errlen, "out of memory"); goto out; }
    cvm__x64asm_tpoff(a, tpoff);
    bin.ext_poll = cvm__x64asm_extern(a, "cvm__aot_poll_any", ext[0]);
    bin.ext_svc = cvm__x64asm_extern(a, m->profile == CVM_PROFILE_SANDBOX ? "cvm__aot_svc_sbx" : "cvm__aot_svc_nat",
                                     ext[m->profile == CVM_PROFILE_SANDBOX ? 2 : 1]);
    if (bin.ext_poll == X64_NOSYM || bin.ext_svc == X64_NOSYM) { snprintf(err, errlen, "out of memory"); goto out; }
    /* the templates go straight into the encoder */
    if (cvm__x64_compile(m, auto_poll, a, &bin, err, errlen)) goto out;
    if ((size = cvm__x64asm_layout(a, aerr, sizeof aerr)) == (size_t)-1) {
        snprintf(err, errlen, "JIT: internal assembler error: %s", aerr);
        goto out;
    }
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    maplen = (size + page - 1) & ~(page - 1);
    mem = near_alloc(maplen ? maplen : page, lo, hi);
    if (!mem) { snprintf(err, errlen, "JIT: no code memory within reach of the runtime"); goto out; }
    if (!maplen) maplen = page;
    if (cvm__x64asm_emit(a, mem, (uint64_t)(uintptr_t)mem, aerr, sizeof aerr)) {
        snprintf(err, errlen, "JIT: internal assembler error: %s", aerr);
        goto out;
    }
    if (mprotect(mem, maplen, PROT_READ | PROT_EXEC) != 0) { snprintf(err, errlen, "JIT: cannot make the code executable"); goto out; }

    /* the image: entry points and (sandbox) the fault map */
    ji = calloc(1, sizeof *ji + (m->nfuncs + 1) * sizeof(void *) + (bin.npc + 1) * 2 * sizeof(uint32_t));
    if (!ji) { snprintf(err, errlen, "out of memory"); goto out; }
    const void **entries = (const void **)(ji + 1);
    uint32_t *pcmap = (uint32_t *)(entries + m->nfuncs + 1);
    uint32_t cs, ce, off;
    if (cvm__x64asm_symoff(a, bin.code_start, &cs) || cvm__x64asm_symoff(a, bin.code_end, &ce)) {
        snprintf(err, errlen, "JIT: no code bounds");
        goto out;
    }
    for (size_t i = 0; i < m->nfuncs; i++) {
        if (cvm__x64asm_symoff(a, bin.fsym[i], &off)) { snprintf(err, errlen, "JIT: function %zu has no code", i); goto out; }
        entries[i] = (uint8_t *)mem + off;
    }
    for (size_t i = 0; i < bin.npc; i++) {
        if (cvm__x64asm_symoff(a, bin.pcsyms[i], &off)) { snprintf(err, errlen, "JIT: instruction %" PRIu32 " has no code", bin.pcwords[i]); goto out; }
        pcmap[2 * i] = off - cs;
        pcmap[2 * i + 1] = bin.pcwords[i];
    }
    ji->img.magic = CVM_AOT_MAGIC;
    ji->img.abi = CVM_AOT_ABI_VERSION;
    ji->img.profile = m->profile;
    ji->img.flags = (auto_poll || (m->flags & CVM_MF_AUTO_POLL)) ? CVM_AOT_IMG_AUTO_POLL : 0;
    ji->img.nfuncs = (uint32_t)m->nfuncs;
    ji->img.npcmap = (uint32_t)bin.npc;
    ji->img.entries = (const void *const *)entries;
    ji->img.pcmap = pcmap;
    ji->img.code_start = (uint8_t *)mem + cs;
    ji->img.code_end = (uint8_t *)mem + ce;
    ji->mem = mem;
    ji->len = maplen;
    *out = &ji->img;
    ji = NULL;
    mem = NULL;
    rc = 0;
out:
    free(ji);
    if (mem) munmap(mem, maplen);
    cvm__x64asm_free(a);
    cvm__x64_bin_free(&bin);
    return rc;
}

void cvm__jit_free(cvm_aot_image *img) {
    if (!img) return;
    jit_image *ji = (jit_image *)img;
    munmap(ji->mem, ji->len);
    free(ji);
}

#else

int cvm__jit_compile(const cvm_module *m, int auto_poll, cvm_aot_image **out, char *err, size_t errlen) {
    (void)m;
    (void)auto_poll;
    *out = NULL;
    snprintf(err, errlen, "the JIT needs x86-64 Linux");
    return -3;
}
void cvm__jit_free(cvm_aot_image *img) { (void)img; }

#endif
