/* threadblob.c - M3b-2a: SetFlip one-shot hook (offset 0) + thread entry (offset 0x200). The thread mmaps RW memory,
 * waits for the payload to fill + make it executable, then CALLS it (passing the shared struct). Execute-only safe; the
 * shared-struct address is a movabs placeholder the payload patches. */
#include <stdint.h>

#include "alloc_shared.h"

static inline __attribute__((always_inline)) struct alloc_shared *sp(void) {
    uint64_t p;
    __asm__ volatile("movabsq $0x5a5a4132425a5a5a, %0" : "=r"(p)); /* A_PLACEHOLDER */
    return (struct alloc_shared *)(uintptr_t)p;
}

typedef uint64_t (*fn6)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef int (*create_t)(uint64_t *, void *, void *, void *, const char *);
typedef int (*usleep_t)(unsigned);
typedef void *(*mmap_t)(void *, uint64_t, int, int, int, int64_t);
typedef uint64_t (*loaded_t)(void *);
typedef int (*open_t)(const char *, int);
typedef int64_t (*read_t)(int, void *, uint64_t);
typedef int (*close_t)(int);

__attribute__((section(".text.thread"), used)) void *a_thread(void *arg) {
    struct alloc_shared *s = (struct alloc_shared *)arg;
    /* allocate the region for the module. Prefer direct memory (the validated path); retry a few
     * times on a transient failure (AllocateDirectMemory can return EAGAIN under memory pressure),
     * then fall back to anonymous mmap - the region is just CPU code + data, so virtual memory is
     * fine for it (the driver allocates its GPU resources separately). */
    s->alloc_base = (uint64_t)-1;
    if (s->alloc_pre) {
        /* 13.00: use the region the loader pre-allocated early (the reghook's mod_region), instead of
         * allocating from here - a late spawned-thread AllocateDirectMemory EAGAINs on 13.00. */
        s->alloc_base = s->alloc_pre;
        s->alloc_errno = 0;
    }
    if (s->alloc_base == (uint64_t)-1 && s->fn_alloc_direct && s->fn_map_direct) {
        typedef int32_t (*alloc_t)(int64_t, int64_t, uint64_t, uint64_t, int32_t, int64_t *);
        typedef int32_t (*map_t)(void **, uint64_t, int32_t, int32_t, int64_t, uint64_t);
        const int64_t end = s->dms ? (int64_t)s->dms : (int64_t)0x380000000LL;
        for (int attempt = 0; attempt < 8 && s->alloc_base == (uint64_t)-1; attempt++) {
            int64_t phys = 0;
            const int32_t arc = ((alloc_t)s->fn_alloc_direct)(0, end, s->alloc_size, 0x20000, 12, &phys);
            s->alloc_errno = arc;
            if (arc == 0) {
                void *v = 0;
                const int32_t mrc = ((map_t)s->fn_map_direct)(&v, s->alloc_size, 0x33, 0, phys, 0x20000);
                s->alloc_errno = mrc;
                if (mrc == 0) {
                    s->alloc_base = (uint64_t)(uintptr_t)v;
                    break;
                }
            }
            if (s->fn_usleep)
                ((usleep_t)s->fn_usleep)(50000); /* 50 ms, then retry */
        }
    }
    if (s->alloc_base == (uint64_t)-1 && s->fn_mmap) {
        void *m = ((mmap_t)s->fn_mmap)(0, s->alloc_size, 0x3, 0x1002, -1, 0);
        if (m != (void *)-1) {
            s->alloc_base = (uint64_t)(uintptr_t)m;
            s->alloc_errno = 0;
        }
    }
    s->alloc_done = 1;
    /* M3e in-process load: if the payload asks for it (image_size != 0 + file fn pointers), read the
     * fully-relocated image from the file INTO our own region with ordinary read(), then report an
     * fnv1a-64 of the bytes so the payload can confirm. The payload never writes this region. */
    if (s->fn_open && s->fn_read && s->fn_close && s->image_size) {
        for (int i = 0; i < 100000 && s->run && !s->image_ready; i++)
            if (s->fn_usleep)
                ((usleep_t)s->fn_usleep)(2000);
        if (s->image_ready) {
            const int fd = ((open_t)s->fn_open)(s->path, 0 /* O_RDONLY */);
            if (fd >= 0) {
                char *const dst = (char *)(uintptr_t)s->alloc_base;
                uint64_t off = 0;
                while (off < s->image_size) {
                    const int64_t n = ((read_t)s->fn_read)(fd, dst + off, s->image_size - off);
                    if (n <= 0)
                        break;
                    off += (uint64_t)n;
                }
                ((close_t)s->fn_close)(fd);
                uint64_t sum = 1469598103934665603ULL; /* fnv1a-64 */
                for (uint64_t i = 0; i < off; i++) {
                    sum ^= (uint64_t)(uint8_t)dst[i];
                    sum *= 1099511628211ULL;
                }
                s->image_checksum = sum;
                s->image_loaded = (off == s->image_size) ? 1 : 2;
            } else {
                s->image_loaded = 3;
            }
        }
    }
    /* wait for the payload to make the region executable */
    for (int i = 0; i < 100000 && s->run && !s->blob_ready; i++)
        if (s->fn_usleep)
            ((usleep_t)s->fn_usleep)(2000);
    if (s->blob_ready && s->alloc_base) {
        /* run the module's C++ static initializers (init_array) before its entry */
        const uint64_t *ia = (const uint64_t *)(uintptr_t)s->init_array_addr;
        for (uint64_t i = 0; i < s->init_array_count; i++)
            if (ia && ia[i])
                ((void (*)(void))(uintptr_t)ia[i])();
        s->call_result = (int64_t)((loaded_t)(uintptr_t)(s->alloc_base + s->entry_offset))(s);
        s->called = 1;
    }
    while (s->run) {
        s->heartbeat++;
        if (s->fn_usleep)
            ((usleep_t)s->fn_usleep)(16000);
    }
    return 0;
}

typedef int32_t (*alloc_dt)(int64_t, int64_t, uint64_t, uint64_t, int32_t, int64_t *);
typedef int32_t (*map_dt)(void **, uint64_t, int32_t, int32_t, int64_t, uint64_t);
typedef int32_t (*avail_dt)(int64_t, int64_t, uint64_t, uint64_t *, int64_t *);

__attribute__((section(".text.sf"), used)) uint64_t a_sf(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                                        uint64_t f) {
    struct alloc_shared *s = sp();
    s->calls++;
    if (!s->created && s->fn_create && s->thread_entry_addr) {
        /* 13.00 late placement: wait until the game's 6.2 GiB type-1 block exists. Before it, the
         * largest free run is ~7 GiB; after it only the ~1 GiB top leftover remains. Allocating before
         * that block would starve it (the game aborts on its own alloc). */
        const int64_t end = s->dms ? (int64_t)s->dms : (int64_t)0x380000000LL;
        if (s->fn_avail_direct && s->dms) {
            uint64_t sz = 0;
            int64_t ph = 0;
            const int32_t arc = ((avail_dt)s->fn_avail_direct)(0, (int64_t)s->dms, 0x200000, &sz, &ph);
            s->avail_rc = (uint64_t)(int64_t)arc;
            s->avail_size = sz;
            s->avail_phys = (uint64_t)ph;
            if (!s->first_probe_done) {
                s->first_probe_done = 1;
                s->first_avail_rc = s->avail_rc;
                s->first_avail_size = sz;
                s->first_avail_phys = s->avail_phys;
            }
            /* With the backport shim (the only workable 13.00 environment) the real direct-memory
             * pool is independent of the game's big block and stays large (probe ~12.7 GiB, rc 0),
             * exactly like 11.40. Do NOT gate on the big block here. */
        }
        s->sf_mod_rc = -111;
        s->sf_pool_rc = -111;
        if (s->fn_alloc_direct && s->fn_map_direct) {
            if (s->alloc_pre == 0 && s->alloc_size) {
                int64_t phys = 0;
                s->sf_mod_rc = ((alloc_dt)s->fn_alloc_direct)(0, end, s->alloc_size, 0x20000, 0, &phys);
                if (s->sf_mod_rc == 0) {
                    void *v = 0;
                    if (((map_dt)s->fn_map_direct)(&v, s->alloc_size, 0x33, 0, phys, 0x20000) == 0)
                        s->alloc_pre = (uint64_t)(uintptr_t)v;
                }
            }
            if (s->pool_base == 0 && s->pool_bytes) {
                /* fit the pool into what is actually free now, after our module region */
                uint64_t target = s->pool_bytes;
                if (s->avail_size) {
                    uint64_t room = s->avail_phys; /* the run's LENGTH: avail_size holds its start (the probe's pointers are swapped) */
                    if (room > s->alloc_size)
                        room -= s->alloc_size;
                    else
                        room = 0;
                    const uint64_t reserve = 0x5000000ULL; /* 80 MiB for the game's pending 13 MiB block */
                    room = room > reserve ? room - reserve : 0;
                    room &= ~0x1fffffULL;
                    if (target > room)
                        target = room;
                }
                if (target >= 0x8000000ULL) { /* >= 128 MiB */
                    int64_t phys = 0;
                    s->sf_pool_rc = ((alloc_dt)s->fn_alloc_direct)(0, end, target, 0x200000, 0, &phys);
                    if (s->sf_pool_rc == 0) {
                        void *v = 0;
                        if (((map_dt)s->fn_map_direct)(&v, target, 0x33, 0, phys, 0x200000) == 0) {
                            s->pool_base = (uint64_t)(uintptr_t)v;
                            s->pool_bytes = target;
                        }
                    }
                }
            }
        }
        s->create_rc = ((create_t)s->fn_create)(&s->tid, 0, (void *)(uintptr_t)s->thread_entry_addr, (void *)s, 0);
        s->created = 1;
    }
    return ((fn6)s->orig_setflip)(a, b, c, d, e, f);
}
