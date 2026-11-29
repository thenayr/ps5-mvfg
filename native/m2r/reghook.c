/* reghook.c - rides along with GTA VI's own sceVideoOutRegisterBuffers2 (2026-11-26, AI-assisted).
 *
 * Flat, position-independent blob (reghook.ld), entry at offset 0, execute-only safe (no data reads of its own; the
 * shared-struct address is a movabs immediate the payload patches). The game's RegisterBuffers2 GOT slot points here.
 * On each call we forward to the game's original registration unchanged, then - at that same moment, the one time the
 * system accepts new scan-out buffers - register our own extra buffers appended after the game's, reusing the game's own
 * attribute pointer so the pixel format matches exactly.
 */
#include <stdint.h>

#include "reg_shared.h"

static inline __attribute__((always_inline)) struct reg_shared *sp(void) {
    uint64_t p;
    __asm__ volatile("movabsq $0x5a5a4d52425a5a5a, %0" : "=r"(p)); /* REG_PLACEHOLDER */
    return (struct reg_shared *)(uintptr_t)p;
}

typedef int32_t (*reg_fn)(int32_t, int32_t, int32_t, void *, int32_t, void *, int32_t, void *);

__attribute__((section(".text.entry"), used)) uint64_t
reg_entry(uint64_t handle, uint64_t set_index, uint64_t start_index, uint64_t buffers, uint64_t count, uint64_t attr,
          uint64_t a7, uint64_t a8) {
    struct reg_shared *s = sp();
    s->seen_calls++;
    /* install the second-allocator hook (13.00): the 6.2 GiB call goes through a different import
     * (0x800299610) than libkernel's AllocateDirectMemory. Patch its GOT slot here, at registration,
     * on the game's main thread - where direct-memory queries/allocations actually work. */
    if (!s->fn_alloc2 && s->got2 && !s->h2_installed) {
        /* not resolved when m2inj armed us: read the slot now, on the game's main thread. Accept it only if it
         * points outside the eboot (a resolved system-library address); otherwise hook2 stays off. */
        const uint64_t eb = s->got2 - REG_VA_GOT2;
        const uint64_t live = *(volatile const uint64_t *)(uintptr_t)s->got2;
        if (live && (live < eb || live >= eb + REG_VA_EBOOT_END))
            s->fn_alloc2 = live;
    }
    if (s->fn_alloc2 && s->got2 && s->hook2_addr && !s->h2_installed) {
        int ok = 0;
        if (s->fn_mprotect) {
            typedef int (*mp_t)(void *, uint64_t, int);
            ok = (((mp_t)s->fn_mprotect)((void *)(uintptr_t)(s->got2 & ~UINT64_C(0xfff)), 0x1000, 3 /* RW */) == 0);
        }
        if (ok) {
            *(volatile uint64_t *)(uintptr_t)s->got2 = s->hook2_addr;
            s->h2_installed = 1;
        }
    }
    s->last[0] = handle;
    s->last[1] = set_index;
    s->last[2] = start_index;
    s->last[3] = count;
    s->last[4] = attr;
    /* Copy the game's attribute struct at CALL time - the pointer is stale by the time anything reads
     * it later (item 62: the bytes 0.5 s after the call were stack garbage). attr0 = first call,
     * attr1 = latest; the pixel-format word lets HDR be detected instead of the /data flag. */
    if (attr) {
        const volatile uint64_t *ap = (const volatile uint64_t *)(uintptr_t)attr;
        uint64_t *dst = s->first_attr_seen ? s->attr1 : s->attr0;
        for (int i = 0; i < 8; i++)
            dst[i] = ap[i];
        s->first_attr_seen = 1;
    }

    /* dump the game's raw buffer-record array (first 96 bytes) so we can read 13.00's actual record
     * layout/stride; the array is in the eboot's data, a 96-byte read is in-bounds. */
    if (buffers) {
        const uint64_t *rb = (const uint64_t *)(uintptr_t)buffers;
        for (int i = 0; i < 12; i++)
            s->raw_rec[i] = rb[i];
    }

    if (s->want_expand && !s->alloc_done && s->fn_alloc && s->fn_map) {
        typedef int32_t (*alloc_t)(int64_t, int64_t, uint64_t, uint64_t, int32_t, int64_t *);
        typedef int32_t (*map_t)(void **, uint64_t, int32_t, int32_t, int64_t, uint64_t);
        uint64_t n = s->nbuf > 6 ? 6 : s->nbuf;
        /* ---- 13.60 (want_mod_region): our direct memory goes at the TOP of [0, dms), stacked downwards ----
         * The game's own blocks are placed first-fit from 0 (allocmon, 13.60): type-11 blocks up to GAME_LOW_END,
         * then the TileHeap (one contiguous WC_GARLIC block, int 0x41 if it fails), then a GAME_MID_BLOCK block,
         * then a 13 MiB one. Anything of ours in that run pushes a later block out and the game stalls (black
         * screen after the splash) or dies in System Init (SIGBUS). So, from dms down: our display buffers, the
         * module region, the driver pool - the pool sized to what stays free above the game's total plus
         * TOP_MARGIN. The backport profiles (late module region + pool) keep the buffers' first-fit placement. */
        typedef int64_t (*dms_t)(void);
        typedef int32_t (*avail_t)(int64_t, int64_t, uint64_t, uint64_t *, int64_t *);
        int64_t dms = s->fn_dms ? ((dms_t)s->fn_dms)() : 0;
        s->dms = dms;
        if (dms > 0 && s->fn_avail) {
            uint64_t asz = 0;
            int64_t aphys = -1;
            s->avail_rc = ((avail_t)s->fn_avail)(0, dms, 0x200000, &asz, &aphys);
            s->avail_size = asz;
            s->avail_phys = aphys;
        }
        const int64_t game_end = GAME_LOW_END + s->tileheap_bytes + GAME_MID_BLOCK + GAME_TOP_BLOCK_BYTES;
        const int64_t top = dms > game_end ? dms : MOD_SEARCH_END;
        const int64_t bufs_bytes = (int64_t)((n * s->buf_bytes + 0x1fffff) & ~UINT64_C(0x1fffff));
        const int64_t buf_lo = s->want_mod_region ? (top - bufs_bytes) & ~(int64_t)0x1fffff : 0;
        const int64_t buf_hi = s->want_mod_region ? top : (int64_t)0x380000000LL;
        for (uint64_t i = 0; i < n; i++) {
            int64_t phys = 0;
            s->alloc_rc[i] = ((alloc_t)s->fn_alloc)(buf_lo, buf_hi, s->buf_bytes, 0x20000, (int32_t)s->buf_mem_type, &phys);
            s->buf_phys[i] = (uint64_t)phys;
            if (s->alloc_rc[i] == 0) {
                void *v = 0;
                s->map_rc[i] = ((map_t)s->fn_map)(&v, s->buf_bytes, 0x33, 0, phys, 0x20000);
                s->buf_virt[i] = (uint64_t)(uintptr_t)v;
            }
        }
        const int64_t region_bytes = MOD_REGION_BYTES;
        const int64_t region_start = (buf_lo - region_bytes) & ~(int64_t)0x1fffff;
        const int64_t pool_top = region_start;
        int64_t pool_want = pool_top - game_end - TOP_MARGIN;
        if (pool_want > (int64_t)MOD_POOL_BYTES)
            pool_want = (int64_t)MOD_POOL_BYTES;
        pool_want &= ~(int64_t)0x1fffff;
        if (pool_want < 0)
            pool_want = 0;
        const int64_t pool_start = pool_top - pool_want;
        s->top_use = (uint64_t)(top - pool_start);
        /* the module region and pool only when they stay clear of the game's run (TileHeap shrunk); otherwise the
         * loader falls back to its late allocation */
        const int region_ok = s->want_mod_region && region_start >= game_end + TOP_MARGIN;
        if (region_ok && s->mod_mem_type != 0xFF) {
            int64_t phys = 0;
            s->mod_alloc_rc = ((alloc_t)s->fn_alloc)(region_start, region_start + region_bytes, MOD_REGION_BYTES,
                                                     0x20000, (int32_t)s->mod_mem_type, &phys);
            if (s->mod_alloc_rc == 0) {
                void *v = 0;
                s->mod_map_rc = ((map_t)s->fn_map)(&v, MOD_REGION_BYTES, 0x33, 0, phys, 0x20000);
                if (s->mod_map_rc == 0) {
                    s->mod_region = (uint64_t)(uintptr_t)v;
                    s->mod_region_bytes = MOD_REGION_BYTES;
                }
            }
        }
        if (region_ok && pool_want > 0) {
            int64_t pphys = 0;
            s->pool_alloc_rc = ((alloc_t)s->fn_alloc)(pool_start, pool_start + pool_want, (uint64_t)pool_want,
                                                      0x200000, (int32_t)s->pool_mem_type, &pphys);
            if (s->pool_alloc_rc == 0) {
                void *v = 0;
                s->pool_map_rc = ((map_t)s->fn_map)(&v, (uint64_t)pool_want, 0x33, 0, pphys, 0x200000);
                if (s->pool_map_rc == 0) {
                    s->pool_base = (uint64_t)(uintptr_t)v;
                    s->pool_bytes = (uint64_t)pool_want;
                    s->pool_phys = (uint64_t)pphys;
                }
            }
        }
        s->alloc_done = 1;
    }

    struct vbuf {
        uint64_t data, meta, r0, r1;
    };

    const int same_as_first = s->expanded && (uint64_t)handle == s->first_handle &&
                              (uint64_t)set_index == s->first_set && (uint64_t)start_index == s->first_start;
    if (s->want_expand && s->alloc_done && attr && (!s->expanded || same_as_first)) {
        /* Register the game's buffers AND ours in the game's own single call: copy the game's records, append ours,
         * and call RegisterBuffers2 once with the larger count. This is the normal multi-buffer path (not a second
         * registration), so the system accepts it. Done again on every later registration of the same handle/set/
         * start (11.60; HDR on 13.00): the game would otherwise drop ours and our indices would no longer exist.
         * A different set is left alone. */
        const struct vbuf *gb = (const struct vbuf *)(uintptr_t)buffers;
        uint64_t gc = count > 8 ? 8 : count;
        uint64_t n = s->nbuf > 6 ? 6 : s->nbuf;
        struct vbuf ext[14];
        for (uint64_t i = 0; i < gc; i++) {
            ext[i] = gb[i];
            /* every registration: with HDR output on 13.60 the game's third registration brings a NEW buffer 0
             * (0x10cbe00000; buffer 1 is the old buffer 0), so the module reads these live per frame */
            if (i < 2)
                s->game_bufs[i] = gb[i].data;
        }
        for (uint64_t i = 0; i < n; i++) {
            if (s->mirror_rec && gc > 0) {
                /* copy the game's buffer-0 record (meta/r0/r1) and only swap in our buffer address;
                 * 13.00 blanks video with meta=0, so this tests whether those fields must be valid */
                ext[gc + i] = gb[0];
                ext[gc + i].data = s->buf_virt[i];
            } else {
                ext[gc + i].data = s->buf_virt[i];
                ext[gc + i].meta = 0;
                ext[gc + i].r0 = 0;
                ext[gc + i].r1 = 0;
            }
        }
        const int32_t rc = ((reg_fn)s->orig_register)((int32_t)handle, (int32_t)set_index, (int32_t)start_index, ext,
                                                      (int32_t)(gc + n), (void *)(uintptr_t)attr, (int32_t)a7,
                                                      (void *)(uintptr_t)a8);
        if (s->expand_count++ == 0)
            s->expand_first_rc = rc;
        s->expand_rc = rc;
        s->game_rc = rc;
        if (rc == 0) {
            s->our_start = start_index + gc;
            s->final_count = gc + n;
            if (!s->expanded) {
                s->expanded = 1;
                s->first_handle = handle;
                s->first_set = set_index;
                s->first_start = start_index;
            }
            return (uint64_t)(int64_t)rc;
        }
        /* Combined call failed: fall back to the game's own call so the game still has its buffers. Ours are not
         * registered now, so expanded goes back to 0 (the loader and the module refuse to use them). */
        s->expanded = 0;
        s->fallback = 1;
    }

    const int32_t game_rc = ((reg_fn)s->orig_register)((int32_t)handle, (int32_t)set_index, (int32_t)start_index,
                                                       (void *)(uintptr_t)buffers, (int32_t)count,
                                                       (void *)(uintptr_t)attr, (int32_t)a7, (void *)(uintptr_t)a8);
    if (!s->expanded)
        s->game_rc = game_rc;
    return (uint64_t)(int64_t)game_rc;
}

/* ---- second direct-memory allocator (13.00's 6.2 GiB call), hooked at registration ----
 * Runs on whatever thread calls it - the game's startup/main thread - where the availability probe
 * is valid. Forwards to the resolved implementation (stored by m2inj) and logs the request, the rc,
 * the physical result, and the largest free run immediately after the call. */
typedef int32_t (*h2_alloc_t)(int64_t, int64_t, uint64_t, uint64_t, int32_t, int64_t *);
typedef int32_t (*h2_avail_t)(int64_t, int64_t, uint64_t, uint64_t *, int64_t *);

__attribute__((section(".hook2text"), used, noinline)) uint64_t
hook2(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
    struct reg_shared *s = sp();
    const int32_t rc = ((h2_alloc_t)s->fn_alloc2)((int64_t)a, (int64_t)b, c, d, (int32_t)e, (int64_t *)(uintptr_t)f);
    /* only the entries inside reg_shared's own page: past it is m3b3c's alloc_shared */
    if (s->h2_n < 64 && __builtin_offsetof(struct reg_shared, h2) + (s->h2_n + 1) * sizeof(struct h2_ent) <=
                            REG_SHARED_PAGE) {
        struct h2_ent *x = &s->h2[s->h2_n];
        x->size = c;
        x->start = a;
        x->end = b;
        x->type = (int32_t)e;
        x->rc = rc;
        x->phys = f ? *(const volatile uint64_t *)(uintptr_t)f : 0;
        x->avail_rc = -1;
        x->avail_size = 0;
        x->avail_phys = 0;
        if (s->fn_avail && s->dms > 0) {
            uint64_t asz = 0;
            int64_t aph = 0;
            const int32_t arc = ((h2_avail_t)s->fn_avail)(0, (int64_t)s->dms, 0x200000, &asz, &aph);
            x->avail_rc = arc;
            x->avail_size = asz;
            x->avail_phys = aph;
        }
        s->h2_n++;
    }
    s->h2_seq++;
    /* The TileHeap has just been placed on the game's main thread - the one context where direct-memory allocation
     * works (the flip thread gets ENOMEM even with GiB free). Under the 13.00 backport shim (its own pool) the module
     * region + pool were taken here; natively they are already stacked at the top by the reghook (reg_entry), and a
     * first-fit allocation here would land in the game's own run, so this only runs when nothing was taken early. */
    if (rc == 0 && (int64_t)c == s->tileheap_bytes && !s->late_done && !s->mod_region) {
        s->late_done = 1;
        typedef int32_t (*alloc_t)(int64_t, int64_t, uint64_t, uint64_t, int32_t, int64_t *);
        typedef int32_t (*map_t)(void **, uint64_t, int32_t, int32_t, int64_t, uint64_t);
        const int64_t search_end = s->dms ? (int64_t)s->dms : (int64_t)0x380000000LL;
        if (s->fn_alloc && s->fn_map) {
            /* Backport shim active (11.40 environment): direct allocations no longer kill scan-out.
             * Take the module region + a conservative pool right after the game's big block. */
            int64_t rphys = 0;
            s->mod_alloc_rc = ((alloc_t)s->fn_alloc)(0, search_end, MOD_REGION_BYTES, 0x20000,
                                                     (int32_t)s->mod_mem_type, &rphys);
            if (s->mod_alloc_rc == 0) {
                void *v = (void *)(uintptr_t)UINT64_C(0x8000000000);
                s->mod_map_rc = ((map_t)s->fn_map)(&v, MOD_REGION_BYTES, 0x33, 0, rphys, 0x20000);
                if (s->mod_map_rc == 0) {
                    s->mod_region = (uint64_t)(uintptr_t)v;
                    s->mod_region_bytes = MOD_REGION_BYTES;
                }
            }
            int64_t pphys = 0;
            s->pool_alloc_rc = ((alloc_t)s->fn_alloc)(0, search_end, (uint64_t)0x40000000 /* 1 GiB */, 0x200000,
                                                      (int32_t)s->pool_mem_type, &pphys);
            if (s->pool_alloc_rc == 0) {
                void *v = (void *)(uintptr_t)UINT64_C(0x8002000000);
                s->pool_map_rc = ((map_t)s->fn_map)(&v, 0x40000000, 0x33, 0, pphys, 0x200000);
                if (s->pool_map_rc == 0) {
                    s->pool_base = (uint64_t)(uintptr_t)v;
                    s->pool_bytes = 0x40000000;
                    s->pool_phys = (uint64_t)pphys;
                }
            }
        }
    }
    return (uint64_t)(int64_t)rc;
}
