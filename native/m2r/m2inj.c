/* m2inj.c - launch-time injector for the RegisterBuffers2 ride-along (2026-11-26, AI-assisted).
 *
 * The game restarts (new pid) on rest/wake and on display changes, so we cannot arm an already-running instance before it
 * registers. Instead: run this first. It polls fast for a GTA VI process, and the instant one appears with its dynamic
 * link ready, it installs the ride-along hook - aiming to beat the game's own startup RegisterBuffers2. Then it waits for
 * that registration, reports whether our buffers appended, and restores.
 *
 * Owner flow: close GTA VI, run this, then launch GTA VI. One run does it.
 */
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/sysctl.h>
#include <sys/user.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>
#include <ps5/mdbg.h>

#include "reghook_blob.h"
#include "reg_shared.h"
#include "proc_write.h"
#include "fw_profiles.h"

#define TITLE_ID "PPSA38500"
#define AUTHID_DEBUGGER UINT64_C(0x4800000000010003)
#define VA_REG_STUB 0x8f678e0u
#define VA_REG_GOT 0xa3eaa28u
#define VA_CAVE REG_VA_CAVE
#define VA_DATA REG_VA_SHARED
#define VA_EBOOT_END 0xe7c8000u
#define BUF_BYTES 33423360ULL
/* NBUF = how many of OUR buffers we append to the game's 2 (total registered = 2 + NBUF). 4 is the
 * frame loop's need (2 gen/real pairs) and the proven 11.40 value. On 13.00 that total (6) blanks
 * video-out; build -DNBUF=1..3 to bisect the count where the picture survives (diagnostic: the
 * frame loop needs 4, so a working low count means the limit, not a usable config). Capped at 6 by
 * the reghook blob and by the shared struct's arrays. */
/* NBUF / MOD_MEM_TYPE / REGHOOK_ALLOC: -D overrides of the firmware row (fw_profiles.h), for diagnostic builds */
static const struct fw_profile *g_fw; /* picked in main() */
static unsigned g_nbuf(void) {
#ifdef NBUF
    return NBUF;
#else
    return g_fw ? g_fw->nbuf : 4;
#endif
}
/* direct-memory type of our display buffers: 12 (display type), the proven recipe. (On 13.60 type 1 blacked the
 * screen just like 12 did with the old placement: the cause was where they sat, reghook.c.) */
#ifndef BUF_MEM_TYPE
#define BUF_MEM_TYPE 12
#endif
#define POLL_MS 30
#ifndef WAIT_LAUNCH_S
#define WAIT_LAUNCH_S 120 /* 0 = no limit (the resident one payload: it waits for every launch) */
#endif
#define WAIT_REG_S 90

typedef struct app_info {
    uint32_t app_id;
    uint64_t unknown1;
    uint32_t app_type;
    char title_id[10];
    char unknown2[0x3c];
} app_info_t;
int sceKernelGetAppInfo(pid_t pid, app_info_t *info);

static void out(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void out(const char *fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fputs(line, stdout);
    fflush(stdout);
    klog_printf("m2inj: %s", line);
}
static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}
static void raise_rights(void) {
    static const uint8_t caps[16] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                     0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    const pid_t self = getpid();
    if (kernel_get_ucred_authid(self) != AUTHID_DEBUGGER) {
        (void)kernel_set_ucred_authid(self, AUTHID_DEBUGGER);
        (void)kernel_set_ucred_caps(self, caps);
    }
}
static pid_t find_game(void) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t len = 0;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0 || len == 0)
        return -1;
    len += len / 4;
    uint8_t *buf = malloc(len);
    if (!buf || sysctl(mib, 4, buf, &len, NULL, 0) != 0) {
        free(buf);
        return -1;
    }
    pid_t found = 0;
    for (uint8_t *p = buf; p + sizeof(int) <= buf + len;) {
        const struct kinfo_proc *ki = (const struct kinfo_proc *)p;
        if (ki->ki_structsize <= 0)
            break;
        app_info_t ai;
        memset(&ai, 0, sizeof(ai));
        if (sceKernelGetAppInfo(ki->ki_pid, &ai) == 0 && strstr(ki->ki_comm, "eboot") != NULL)
            for (size_t o = 0; o + 9 <= sizeof(ai); o++)
                if (memcmp((const char *)&ai + o, TITLE_ID, 9) == 0)
                    found = ki->ki_pid;
        p += ki->ki_structsize;
    }
    free(buf);
    return found;
}
static int proc_alive(pid_t pid) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid};
    static unsigned char buf[8192];
    size_t len = sizeof(buf);
    return (sysctl(mib, 4, buf, &len, NULL, 0) == 0 && len != 0 && ((struct kinfo_proc *)buf)->ki_pid == pid);
}
static int proc_stopped(pid_t pid) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid};
    static unsigned char buf[8192];
    size_t len = sizeof(buf);
    if (sysctl(mib, 4, buf, &len, NULL, 0) != 0 || len == 0)
        return -1;
    return ((struct kinfo_proc *)buf)->ki_stat == 4;
}
static int rd(pid_t pid, uintptr_t addr, void *dst, size_t n) {
    memset(dst, 0, n);
    return mdbg_copyout(pid, (intptr_t)addr, dst, n);
}
static int wr(pid_t pid, uintptr_t addr, const void *src, size_t n) {
    uint8_t tmp[16];
    if (n <= sizeof(tmp)) {
        if (proc_copyin_paged(kernel_proc_copyin, pid, src, addr, n) == 0 && rd(pid, addr, tmp, n) == 0 &&
            memcmp(tmp, src, n) == 0)
            return 0;
        if (proc_copyin_paged(mdbg_copyin, pid, src, addr, n) == 0 && rd(pid, addr, tmp, n) == 0 &&
            memcmp(tmp, src, n) == 0)
            return 0;
        return -1;
    }
    uint8_t *back = malloc(n);
    if (!back)
        return -1;
    int ok = (proc_copyin_paged(kernel_proc_copyin, pid, src, addr, n) == 0 && rd(pid, addr, back, n) == 0 &&
              memcmp(back, src, n) == 0);
    if (!ok)
        ok = (proc_copyin_paged(mdbg_copyin, pid, src, addr, n) == 0 && rd(pid, addr, back, n) == 0 &&
              memcmp(back, src, n) == 0);
    free(back);
    return ok ? 0 : -1;
}
static int set_got(pid_t pid, uintptr_t got, uint64_t value) {
    int stopped = (kill(pid, SIGSTOP) == 0);
    if (stopped)
        for (int i = 0; i < 50 && proc_stopped(pid) != 1; i++)
            sleep_ms(2);
    const int r = wr(pid, got, &value, 8);
    if (stopped)
        for (int i = 0; i < 10; i++) {
            kill(pid, SIGCONT);
            sleep_ms(3);
            if (proc_stopped(pid) == 0)
                break;
        }
    return r;
}
static uintptr_t lib_sym(pid_t pid, const char *const *libs, int nlibs, const char *sym) {
    for (int i = 0; i < nlibs; i++) {
        uint32_t h = 0;
        if (kernel_dynlib_handle(pid, libs[i], &h) == 0) {
            const intptr_t a = kernel_dynlib_dlsym(pid, h, sym);
            if (a)
                return (uintptr_t)a;
        }
    }
    return 0;
}

#ifdef M2INJ_VERIFY
/* the one payload (native/one) defines this: 1 = the game's code is the build these addresses are for. `native` =
 * the firmware's row places our memory early (want_mod_region): the TileHeap must then be shrunk to make room */
int M2INJ_VERIFY(int pid, uintptr_t base, int native);
#endif

/* Try to install the hook on `pid`. Returns 1 if installed (or already ours), 0 if the process is not ready yet,
 * -1 (M2INJ_VERIFY builds only) if the game is not the build these addresses are for - nothing written. */
static int try_install(pid_t pid, uintptr_t *data_out) {
    const uintptr_t base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
    if (!base)
        return 0;
    uint8_t stub[6];
    if (rd(pid, base + VA_REG_STUB, stub, 6) != 0 || stub[0] != 0xff || stub[1] != 0x25)
        return 0;
    int32_t disp = 0;
    memcpy(&disp, stub + 2, 4);
    const uintptr_t got = base + VA_REG_STUB + 6 + (intptr_t)disp;
    if (got != base + VA_REG_GOT)
        return 0;
    const uintptr_t cave = base + VA_CAVE, data = base + VA_DATA;
    uint64_t cur = 0;
    if (rd(pid, got, &cur, 8) != 0)
        return 0;
    *data_out = data;
    if (cur == cave)
        return 1; /* already hooked */
    if (!cur || (cur >= base && cur < base + VA_EBOOT_END))
        return 0; /* GOT not linked yet */
#ifdef M2INJ_VERIFY
    if (!M2INJ_VERIFY((int)pid, base, (int)g_fw->want_mod_region))
        return -1;
#endif

    const char *const kl[] = {"libkernel.sprx", "libkernel_sys.sprx", "libkernel_web.sprx"};
    const uintptr_t fa = lib_sym(pid, kl, 3, "sceKernelAllocateDirectMemory");
    const uintptr_t fm = lib_sym(pid, kl, 3, "sceKernelMapDirectMemory");
    const uintptr_t fmm = lib_sym(pid, kl, 3, "mmap"); /* CPU/flexible memory for the module region */
    const uintptr_t fdms = lib_sym(pid, kl, 3, "sceKernelGetDirectMemorySize");
    const uintptr_t fav = lib_sym(pid, kl, 3, "sceKernelAvailableDirectMemorySize");
    const uintptr_t fmp = lib_sym(pid, kl, 3, "mprotect");
    if (!fa || !fm)
        return 0;

    static uint8_t blob[REG_BLOB_MAX];
    memcpy(blob, reghook_blob, reghook_blob_len);
    int nph = 0;
    for (unsigned i = 0; i + 8 <= reghook_blob_len; i++) {
        uint64_t v;
        memcpy(&v, blob + i, 8);
        if (v == REG_PLACEHOLDER) {
            uint64_t da = data;
            memcpy(blob + i, &da, 8);
            nph++;
        }
    }
    if (nph < 1) {
        out("ABORT: placeholder x%d (need >=1)\n", nph);
        return 0;
    }
    out("blob placeholders patched: %d\n", nph);
    struct reg_shared s;
    memset(&s, 0, sizeof(s));
    s.magic = REG_MAGIC;
    s.orig_register = cur;
    s.fn_alloc = fa;
    s.fn_map = fm;
    s.fn_mmap = fmm;
    s.fn_dms = fdms;
    s.fn_avail = fav;
    /* The 6.2 GiB startup allocation goes through a second direct-memory implementation (GOT slot
     * base+REG_VA_GOT2). Use the slot's live resolved value if it is resolved now. If it is still lazy (or
     * points into the eboot), leave fn_alloc2 = 0: the reghook re-reads the slot at registration and skips
     * hook2 if it is still unresolved. The old fallback, 0x800299610, was 13.00's system-library address -
     * on any other firmware (11.60) it is a wild jump at the game's 6.2 GiB allocation. Without hook2 the
     * module region + pool are taken late by the SetFlip hook (threadblob a_sf), the 11.40 path. */
    uint64_t v2 = 0;
    (void)rd(pid, base + REG_VA_GOT2, &v2, 8);
    s.fn_alloc2 = fw_alloc2_at_arm(g_fw, v2, base, REG_VA_EBOOT_END);
    out("second allocator GOT %#lx = %#lx -> fn_alloc2 %#lx (%s)\n", (unsigned long)(base + REG_VA_GOT2),
        (unsigned long)v2, (unsigned long)s.fn_alloc2,
        !s.fn_alloc2 ? "unresolved: re-read at registration" : s.fn_alloc2 == v2 ? "resolved" : "firmware fallback");

    s.fn_mprotect = fmp;
    s.got2 = base + REG_VA_GOT2;
    s.hook2_addr = base + VA_CAVE + REG_HOOK2_OFF;
    s.want_expand = 1;
    s.nbuf = g_nbuf();
    s.buf_bytes = BUF_BYTES;
    s.buf_mem_type = BUF_MEM_TYPE;
#ifdef MIRROR_REC
    s.mirror_rec = 1; /* our appended record copies the game's buffer-0 record fields (13.00 diag) */
#endif
    /* 13.00 / 11.60: the SetFlip hook (threadblob a_sf, the game's flip thread) or hook2 allocates the module
     * region + pool LATE, where it works under the backport shim; the reghook allocates only the buffers there.
     * 13.60 (native, want_mod_region): the reghook stacks buffers, module region and driver pool at the top of
     * direct memory at registration (reghook.c, only when they stay clear of the game's run, i.e. with the
     * TileHeap shrunk) - late, the game has taken everything and a first-fit allocation anywhere in its run
     * black-screens or crashes it. There hook2 is not armed at all (got2 = 0). -DREGHOOK_ALLOC=1 forces the
     * early placement. */
    s.want_mod_region = g_fw->want_mod_region;
#ifdef REGHOOK_ALLOC
    s.want_mod_region = 1;
#endif
    if (s.want_mod_region)
        s.got2 = 0;
    /* the TileHeap size the game will ask for: the live immediate of its allocation call (eboot 0x85443a2,
     * movabs rdx, size) - TILEHEAP_ORIG, or less once the one payload has shrunk it */
    s.tileheap_bytes = TILEHEAP_ORIG;
    (void)rd(pid, base + 0x85443a4u, &s.tileheap_bytes, 8);
    out("TileHeap: %ld MiB\n", (long)(s.tileheap_bytes >> 20));
    /* module-region memory: DIRECT of this type (the driver needs GPU-window memory, handoff fix #1);
     * 0xFF = mmap/CPU. 12 = the proven 11.40 recipe and what PS5SX2 uses on this console for CPU-heavy
     * memory and JIT code. 2 (the 13.00-native workaround) is NOT CPU-cached here: under the backport
     * shim the module's code ran ~15x slow from it (76 compiles ~3 min vs ~11 s on 11.40, run
     * fg60-run4). Under the shim type 12 keeps the picture (bp_helper protects scan-out); natively
     * any early direct alloc black-screened 13.00. Build -DMOD_MEM_TYPE=N to try another. */
#ifdef MOD_MEM_TYPE
    s.mod_mem_type = MOD_MEM_TYPE;
#else
    s.mod_mem_type = g_fw->mod_mem_type;
#endif
    s.pool_mem_type = MOD_POOL_TYPE;
#ifdef NO_LATE_ALLOC
    s.late_done = 1; /* control build: hook2 only logs the game's requests, it allocates nothing of ours */
#endif
    if (wr(pid, data, &s, sizeof(s)) != 0 || wr(pid, cave, blob, reghook_blob_len) != 0)
        return 0;
    if (set_got(pid, got, cave) != 0)
        return 0;
    out("hooked pid %d (installed before/at startup)\n", pid);
    return 1;
}

int main(void) {
#if WAIT_LAUNCH_S
    out("m2inj: launch-time injector. Close GTA VI, then launch it now. Waiting up to %d s...\n", WAIT_LAUNCH_S);
#else
    out("m2inj: launch-time injector, waiting for GTA VI to launch...\n");
#endif
    raise_rights();
    const uint32_t fw = kernel_get_fw_version();
    g_fw = fw_profile_for(fw);
    if (!g_fw) {
        out("firmware %#x has no profile in fw_profiles.h (supported: 13.00, 11.60, 13.60): nothing done\nm2inj: done\n",
            fw);
        return 1;
    }
    out("firmware %#x -> profile %s%s\n", fw, g_fw->name, g_fw->tested ? "" : " (UNTESTED on this firmware)");
    pid_t hooked = 0;
    uintptr_t data = 0;
    const int iters = WAIT_LAUNCH_S * 1000 / POLL_MS;
    for (int i = 0; (!WAIT_LAUNCH_S || i < iters) && !hooked; i++) {
        pid_t pid = find_game();
        const int t = pid > 0 ? try_install(pid, &data) : 0;
        if (t < 0) {
            out("this GTA VI is not the build these addresses were made for: nothing written\nm2inj: done\n");
            return 2;
        }
        if (t > 0)
            hooked = pid;
        else
            sleep_ms(POLL_MS);
        if (WAIT_LAUNCH_S && i % (8000 / POLL_MS) == (8000 / POLL_MS) - 1)
            out("...still watching for a fresh GTA VI launch (%ds)\n", (i + 1) * POLL_MS / 1000);
    }
    if (!hooked) {
        out("no GTA VI process became hookable in time\nm2inj: done\n");
        return 1;
    }
    out("waiting for the game's startup registration (up to %d s)...\n", WAIT_REG_S);
    struct reg_shared s;
    const int riters = WAIT_REG_S * 1000 / POLL_MS;
    for (int i = 0; i < riters; i++) {
        if (!proc_alive(hooked)) {
            out("the game process ended before registering\nm2inj: done\n");
            return 1;
        }
        rd(hooked, data, &s, sizeof(s));
        if (s.seen_calls > 0)
            break;
        sleep_ms(POLL_MS);
        if (i % (8000 / POLL_MS) == (8000 / POLL_MS) - 1)
            out("...hooked pid %d, waiting for its registration (%ds)\n", hooked, (i + 1) * POLL_MS / 1000);
    }
    rd(hooked, data, &s, sizeof(s));
    out("seen_calls %lu\n", (unsigned long)s.seen_calls);
    if (s.seen_calls == 0) {
        out("the game did not call RegisterBuffers2 within the window (or it registered before we hooked). The hook is\n");
        out("resident; if the game is displaying, it already registered and we lost the race -> need the static approach.\n");
        out("m2inj: done\n");
        return 1;
    }
    out("game call: handle %#lx set %lu start %lu count %lu attr %#lx; game buffers %#lx %#lx\n", (unsigned long)s.last[0],
        (unsigned long)s.last[1], (unsigned long)s.last[2], (unsigned long)s.last[3], (unsigned long)s.last[4],
        (unsigned long)s.game_bufs[0], (unsigned long)s.game_bufs[1]);
    for (unsigned i = 0; i < g_nbuf(); i++)
        out("  our buf[%u] alloc_rc %ld phys %#lx map_rc %ld virt %#lx\n", i, (long)s.alloc_rc[i],
            (unsigned long)s.buf_phys[i], (long)s.map_rc[i], (unsigned long)s.buf_virt[i]);
    out("game record dump (first 96 bytes of its buffer array, as u64):\n");
    for (int i = 0; i < 12; i += 4)
        out("  [%2d] %#018lx %#018lx %#018lx %#018lx\n", i, (unsigned long)s.raw_rec[i],
            (unsigned long)s.raw_rec[i + 1], (unsigned long)s.raw_rec[i + 2], (unsigned long)s.raw_rec[i + 3]);
    out("module region (pre-allocated early, mem_type %lu): virt %#lx bytes %#lx alloc_rc %#lx map_rc %#lx\n",
        (unsigned long)s.mod_mem_type, (unsigned long)s.mod_region, (unsigned long)s.mod_region_bytes,
        (unsigned long)(uint64_t)s.mod_alloc_rc, (unsigned long)(uint64_t)s.mod_map_rc);
    /* sceKernelAvailableDirectMemorySize(start, end, align, &phys, &size): the hooks pass the out
     * pointers in the opposite order, so the names are swapped - avail_size holds where the largest free run
     * starts and avail_phys how long it is (it starts right after our buffers and ends at dms). */
    out("dms probe: dms %#llx (%lld MiB) avail_rc %#lx; largest free run after our buffers: at phys %#llx, %#llx bytes "
        "(%lld MiB)\n",
        (unsigned long long)s.dms, (long long)(s.dms >> 20), (unsigned long)(uint64_t)s.avail_rc,
        (unsigned long long)s.avail_size, (unsigned long long)s.avail_phys, (long long)(s.avail_phys >> 20));
    out("top placement: top_use %#llx; pool at %#llx phys %#llx\n", (unsigned long long)s.top_use,
        (unsigned long long)s.pool_base, (unsigned long long)s.pool_phys);
    out("second-allocator hook: installed %lu got2 %#lx -> hook2 %#lx (fn %#llx, mprotect %#lx)\n",
        (unsigned long)s.h2_installed, (unsigned long)s.got2, (unsigned long)s.hook2_addr,
        (unsigned long long)s.fn_alloc2, (unsigned long)s.fn_mprotect);
    out("device-memory pool (early, type %lu): base %#lx bytes %#lx alloc_rc %#lx map_rc %#lx\n",
        (unsigned long)s.pool_mem_type,
        (unsigned long)s.pool_base, (unsigned long)s.pool_bytes, (unsigned long)(uint64_t)s.pool_alloc_rc,
        (unsigned long)(uint64_t)s.pool_map_rc);
    out("combined registration: count %lu, rc %#lx (%ld)%s%s\n", (unsigned long)s.final_count,
        (unsigned long)(uint64_t)s.expand_rc, (long)s.expand_rc, s.fallback ? "  [fell back to the game's own call]" : "",
        s.mirror_rec ? "  [mirror_rec: our record copies the game's]" : "");
    if (s.expanded)
        out("SUCCESS: %lu buffers registered in one call; our %u are at indices %lu..%lu. We can flip them for generated "
            "frames.\n",
            (unsigned long)s.final_count, g_nbuf(), (unsigned long)s.our_start,
            (unsigned long)(s.our_start + g_nbuf() - 1));
    else
        out("combined call refused (game still has its own buffers via fallback). Next: vary our buffer memory type.\n");
    out("m2inj: done\n");
    return 0;
}
