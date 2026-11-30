/* gta6fg.c - the one payload (2026-11-29, AI-assisted; HANDOFF item 54): m2inj + wait for the world + m3b3c.
 *
 * Owner flow: send gta6-fg.elf once (or put it in the payload manager's autoload), launch GTA VI, play. It stays
 * running and sets frame generation up at every GTA VI launch; frame generation comes on by itself once the game
 * draws its world (~5 s of it), the same moment the two-payload flow used ("in scene, send the module").
 * One instance: a second send says "already running" and exits (a loopback UDP port as the lock, as pssroff.c).
 *
 * Per launch:
 *   1. wait until no GTA VI is running: m2inj must catch a launch, and one module per launch (a second module
 *      wedges the console, HANDOFF operational rules);
 *   2. m2inj_main (part_m2inj.c = m2inj.c unchanged): hook the launch, append our 4 display buffers;
 *   3. check the combined registration succeeded (reg_shared.expanded) - else stop, nothing loaded;
 *   4. wait for the world: a 22-byte counting stub on the fallback upscaler's apply slot (vtable slot 13) - the game
 *      calls it only while it draws the world (not in menus or loading, HANDOFF item 53). ~16 calls/s for 5 s in a row
 *      = in the world. Then the slot is put back (mvview checks it holds the original) - the stub stays, unused;
 *   5. m3b3c_main (part_m3b3c.c = m3b3c.c unchanged): load the module into the same pid.
 *   6. wait for that game to close, then back to 1.
 * Progress: stdout/klog ("gta6-fg:") and /data/gta6-fg-loader.txt.
 */
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/user.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>
#include <ps5/mdbg.h>

#include "reg_shared.h"
#include "alloc_shared.h"
#include "proc_write.h"

int m2inj_main(void);
int m3b3c_main(void);

#define TITLE_ID "PPSA38500"
#define AUTHID_DEBUGGER UINT64_C(0x4800000000010003)
#define VA_REG_DATA REG_VA_SHARED         /* m2inj's reg_shared */
#define VA_APPLY_SLOT (0xa34c4e0u + 13u * 8u) /* the fallback upscaler's vtable, slot 13 = apply (mvview.inc) */
#define VA_APPLY_ORIG 0x62eae60u
#define VA_STUB ONE_VA_STUB               /* after the threadblob's thread part (m3b2/build-blobs.sh checks it ends before) */
#define VA_STUB_END LAYOUT_CODE_B_END
#define VA_ALLOC_DATA ALLOC_VA_SHARED     /* m3b3c's alloc_shared */
#define VA_COUNT ONE_VA_COUNT             /* the stub's call counter: the last 8 bytes of our data, past both structs */
#define LOG_PATH "/data/gta6-fg-loader.txt" /* the current launch's log (cleared at each launch) */
#define LOCK_PORT 47993                     /* loopback UDP, the one-instance lock (pssroff.c 47992, VI-Patch 47991) */
#ifndef ONE_60
#define ONE_60 0 /* build.sh VARIANT=60: the 30->60 Lossless Scaling module (m3b3c.elf 9ee710a7) */
#endif
#ifndef ONE_TESTER
#define ONE_TESTER 0 /* build.sh TESTER=1: no Lossless.dll inside (the player brings their own) */
#endif
/* ONE_DIAG (build.sh DIAG=1, item 58): the fingerprint mismatch is a logged warning, not a stop, so a run on a
 * tester's different build still produces logs; the per-write guards stay hard (checks.inc). */
#ifndef ONE_CONTROL
#define ONE_CONTROL 0 /* build.sh CONTROL=1: the launch hook with no buffers and no memory of ours, no module */
#endif
#if ONE_60
#define ONE_NAME_V "30->60, Lossless Scaling (the module of m3b3c.elf 9ee710a7)"
#else
#define ONE_NAME_V "40->120, motion-vector frame generation"
#endif
#if ONE_TESTER
#define ONE_NAME_T ONE_NAME_V ", tester build"
#else
#define ONE_NAME_T ONE_NAME_V
#endif
#ifdef ONE_DIAG
#define ONE_NAME ONE_NAME_T ", DIAGNOSTIC (version check is a warning)"
#else
#define ONE_NAME ONE_NAME_T
#endif
#define WORLD_SAMPLE_MS 500
#define WORLD_MIN_CALLS 8   /* per sample: >= 16 calls/s (the game runs ~40) */
#define WORLD_SAMPLES 10    /* in a row: 5 s of world */
#define WORLD_MAX_S (30 * 60)

_Static_assert(VA_REG_DATA + sizeof(struct reg_shared) <= VA_COUNT, "reg_shared overlaps the stub counter");
_Static_assert(VA_ALLOC_DATA + sizeof(struct alloc_shared) <= VA_COUNT, "alloc_shared overlaps the stub counter");
#define STUB_LEN 21u /* lock inc [counter] (8) + movabs r11, orig (10) + jmp r11 (3) */
_Static_assert(VA_STUB + STUB_LEN <= VA_STUB_END, "stub does not fit the cave gap");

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
    klog_printf("gta6-fg: %s", line);
    const int fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0777);
    if (fd >= 0) {
        (void)write(fd, line, strlen(line));
        close(fd);
    }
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
static int proc_stopped(pid_t pid) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid};
    static unsigned char buf[8192];
    size_t len = sizeof(buf);
    if (sysctl(mib, 4, buf, &len, NULL, 0) != 0 || len == 0 || ((struct kinfo_proc *)buf)->ki_pid != pid)
        return -1; /* gone */
    return ((struct kinfo_proc *)buf)->ki_stat == 4;
}
static int rd(pid_t pid, uintptr_t addr, void *dst, size_t n) {
    memset(dst, 0, n);
    return mdbg_copyout(pid, (intptr_t)addr, dst, n);
}
static int wr(pid_t pid, uintptr_t addr, const void *src, size_t n) {
    uint8_t back[64];
    if (n > sizeof(back))
        return -1;
    if (proc_copyin_paged(kernel_proc_copyin, pid, src, addr, n) == 0 && rd(pid, addr, back, n) == 0 &&
        memcmp(back, src, n) == 0)
        return 0;
    if (proc_copyin_paged(mdbg_copyin, pid, src, addr, n) == 0 && rd(pid, addr, back, n) == 0 && memcmp(back, src, n) == 0)
        return 0;
    return -1;
}
/* 8-byte values the game reads (GOT / vtable slots, code immediates): written with the game stopped, as m2inj's
 * set_got. Returns 0 when every write went in. */
static int set_ptrs(pid_t pid, size_t n, const uintptr_t *at, const uint64_t *value) {
    const int stopped = (kill(pid, SIGSTOP) == 0);
    if (stopped)
        for (int i = 0; i < 50 && proc_stopped(pid) != 1; i++)
            sleep_ms(2);
    int r = 0;
    for (size_t k = 0; k < n; k++)
        if (wr(pid, at[k], &value[k], 8) != 0)
            r = -1;
    if (stopped)
        for (int i = 0; i < 10; i++) {
            kill(pid, SIGCONT);
            sleep_ms(3);
            if (proc_stopped(pid) == 0)
                break;
        }
    return r;
}
static int set_ptr(pid_t pid, uintptr_t at, uint64_t value) {
    return set_ptrs(pid, 1, &at, &value);
}

/* item 62: every display-buffer registration the game makes, logged as it appears (read-only, from outside the game).
 * reghook.c appends our 4 buffers to the FIRST RegisterBuffers2 only; in HDR the frame loop's first flip got
 * SCE_VIDEO_OUT_ERROR_INVALID_INDEX, as if the game registered its buffers again and dropped ours. reg_shared counts
 * every call (seen_calls) and keeps the latest one's arguments (last[]); the attribute struct it points at is read
 * right away (it may already be gone - it is often on the caller's stack) because its pixel format says SDR or HDR. */
#ifndef ONE_REG_WATCH_S
#define ONE_REG_WATCH_S 30 /* how long to keep watching after the module is in */
#endif
static uint64_t g_reg_seen = 0;
static uint64_t g_alloc_shown = 0; /* poll_alloc_log: entries printed so far in this launch */
static int g_late_shown = 0;
static void watch_registrations(pid_t pid, uintptr_t base, const char *when) {
    struct reg_shared rs;
    if (rd(pid, base + VA_REG_DATA, &rs, sizeof(rs)) != 0 || rs.magic != REG_MAGIC || rs.seen_calls == g_reg_seen)
        return;
    out("registration #%lu (%s): handle %#lx set %lu start %lu count %lu attr %#lx | ours: expanded %lu at index %lu, "
        "total %lu\n",
        (unsigned long)rs.seen_calls, when, (unsigned long)rs.last[0], (unsigned long)rs.last[1],
        (unsigned long)rs.last[2], (unsigned long)rs.last[3], (unsigned long)rs.last[4], (unsigned long)rs.expanded,
        (unsigned long)rs.our_start, (unsigned long)rs.final_count);
    if (rs.seen_calls > g_reg_seen + 1 && g_reg_seen)
        out("  (%lu calls since the last look: only the latest one's arguments are kept)\n",
            (unsigned long)(rs.seen_calls - g_reg_seen));
    uint64_t a[8];
    if (rs.last[4] && rd(pid, (uintptr_t)rs.last[4], a, sizeof(a)) == 0)
        out("  attribute bytes: %016lx %016lx %016lx %016lx %016lx %016lx %016lx %016lx\n", (unsigned long)a[0],
            (unsigned long)a[1], (unsigned long)a[2], (unsigned long)a[3], (unsigned long)a[4], (unsigned long)a[5],
            (unsigned long)a[6], (unsigned long)a[7]);
    g_reg_seen = rs.seen_calls;
}

#include "checks.inc"

#if !ONE_60 && !ONE_CONTROL
#include "inputs_report.inc"
#endif

/* The launch hook's second-allocator log (reghook.c hook2: every direct-memory request the game makes through that
 * import after its registration, its result and the largest free run left), printed as it grows - if the game dies
 * at start-up, the last lines say on which request. Also the hook's own late allocation (module region + pool).
 * (avail_size / avail_phys are swapped in the struct: see m2inj's dms probe line.) */
static void poll_alloc_log(pid_t pid, uintptr_t base) {
    static struct reg_shared rs;
    if (rd(pid, base + VA_REG_DATA, &rs, sizeof(rs)) != 0 || rs.magic != REG_MAGIC)
        return;
    const uint64_t n = rs.h2_n > 64 ? 64 : rs.h2_n;
    for (; g_alloc_shown < n; g_alloc_shown++) {
        const struct h2_ent *x = &rs.h2[g_alloc_shown];
        out("  game alloc #%lu: %lu MiB (%#lx) type %d in [%#lx, %#lx) -> rc %#x phys %#lx; then largest free run "
            "%lu MiB at %#lx (rc %#lx)\n",
            (unsigned long)g_alloc_shown, (unsigned long)(x->size >> 20), (unsigned long)x->size, (int)x->type,
            (unsigned long)x->start, (unsigned long)x->end, (unsigned)x->rc, (unsigned long)x->phys,
            (unsigned long)((uint64_t)x->avail_phys >> 20), (unsigned long)x->avail_size,
            (unsigned long)(uint64_t)x->avail_rc);
    }
    if (rs.late_done && !g_late_shown) {
        g_late_shown = 1;
        out("  our late allocation (after the game's big block): module region rc %#lx map %#lx at %#lx; pool rc %#lx "
            "map %#lx at %#lx (%lu MiB, phys %#lx)\n",
            (unsigned long)(uint64_t)rs.mod_alloc_rc, (unsigned long)(uint64_t)rs.mod_map_rc,
            (unsigned long)rs.mod_region, (unsigned long)(uint64_t)rs.pool_alloc_rc,
            (unsigned long)(uint64_t)rs.pool_map_rc, (unsigned long)rs.pool_base, (unsigned long)(rs.pool_bytes >> 20),
            (unsigned long)rs.pool_phys);
    }
}

/* 1 = the game is drawing its world; 0 = gave up (the game ended, timed out, or the stub could not go in) */
static int wait_for_world(pid_t pid, uintptr_t base) {
    const uintptr_t slot = base + VA_APPLY_SLOT, orig = base + VA_APPLY_ORIG;
    const uintptr_t stub = base + VA_STUB, count = base + VA_COUNT;
    uint64_t cur = 0;
    if (rd(pid, slot, &cur, 8) != 0 || cur != orig) {
        out("the upscaler's apply slot holds %#lx, not the original %#lx: not touching it, stopping\n",
            (unsigned long)cur, (unsigned long)orig);
        return 0;
    }
    uint8_t gap[STUB_LEN];
    rd(pid, stub, gap, sizeof(gap));
    for (size_t i = 1; i < sizeof(gap); i++)
        if (gap[i] != gap[0]) {
            out("the cave gap at %#lx is not empty padding: stopping\n", (unsigned long)stub);
            return 0;
        }
    /* lock inc qword [rip + (count - (stub + 8))]; movabs r11, orig; jmp r11.
     * The game's code pages are execute-only (m0b/build.sh refuses rip-relative blob code for this reason), so
     * the stub reads no data from them: the first build's jmp [rip + 0] would have faulted at the first call
     * (run 1 never got one - the game was closed first, item 54). The counter is in the data segment.
     * r11 is a scratch register at a call boundary (no arguments in it), so the apply function sees its
     * arguments unchanged. */
    uint8_t code[STUB_LEN] = {0xf0, 0x48, 0xff, 0x05, 0, 0, 0, 0, 0x49, 0xbb, 0, 0, 0, 0, 0, 0, 0, 0, 0x41, 0xff, 0xe3};
    const int64_t rel = (int64_t)count - (int64_t)(stub + 8);
    if (rel > INT32_MAX || rel < INT32_MIN)
        return 0;
    const int32_t rel32 = (int32_t)rel;
    memcpy(code + 4, &rel32, 4);
    const uint64_t o64 = orig;
    memcpy(code + 10, &o64, 8);
    const uint64_t zero = 0;
    if (wr(pid, count, &zero, 8) != 0 || wr(pid, stub, code, sizeof(code)) != 0) {
        out("could not write the counting stub: stopping\n");
        return 0;
    }
    if (set_ptr(pid, slot, stub) != 0) {
        out("could not point the apply slot at the stub: stopping\n");
        return 0;
    }
    out("waiting for the game world (counting the upscaler's calls; menus and loading do not call it)...\n");
    uint64_t last = 0, calls = 0;
    int run = 0, world = 0;
    const int samples = WORLD_MAX_S * 1000 / WORLD_SAMPLE_MS;
    for (int i = 0; i < samples; i++) {
        for (int k = 0; k < WORLD_SAMPLE_MS / 25; k++) { /* the allocation log, often: the game may die mid-sample */
            sleep_ms(25);
            poll_alloc_log(pid, base);
        }
        if (proc_stopped(pid) < 0) {
            out("the game closed (or crashed) while waiting, upscaler calls %lu\n", (unsigned long)calls);
            return 0;
        }
        rd(pid, count, &calls, 8);
        watch_registrations(pid, base, "waiting for the world"); /* item 62 */
        run = (calls - last >= WORLD_MIN_CALLS) ? run + 1 : 0;
        last = calls;
        if (run >= WORLD_SAMPLES) {
            world = 1;
            break;
        }
        if (i % 20 == 19)
            out("...still waiting for the world (%d s, upscaler calls so far %lu)\n", (i + 1) * WORLD_SAMPLE_MS / 1000,
                (unsigned long)calls);
    }
    if (set_ptr(pid, slot, orig) != 0) {
        out("WARNING: could not put the apply slot back (%#lx): not loading (mvview would refuse it)\n",
            (unsigned long)orig);
        return 0;
    }
    sleep_ms(200);
    if (!world)
        out("no world after %d min: stopping, nothing loaded (slot restored)\n", WORLD_MAX_S / 60);
    else
        out("in the world (upscaler calls %lu); slot restored -> loading frame generation\n", (unsigned long)calls);
    return world;
}

/* VR step 3 (reg_shared.h VR_VA_CAM_*): the jump into the camera stub. Inert until the module arms the slot, so it goes
 * in for every launch; a site or cave not as expected leaves the game untouched (head tracking then stays off). The
 * stub (S = VR_VA_CAM_STUB, code pages are execute-only: it reads only the slot, in our data):
 *   S+0   cmp qword [rip -> slot], 0     48 83 3d rel32 00
 *   S+8   je S+16                        74 06
 *   S+10  jmp qword [rip -> slot]        ff 25 rel32           the module's vr_cam_entry
 *   S+16  mov rax, [rbx+0x258]           48 8b 83 58 02 00 00  the replaced instruction
 *   S+23  jmp site+7                     e9 rel32
 * and the site: jmp S, nop, nop. The site goes in with the game stopped (an instruction half-written could run). */
static void install_cam_hook(pid_t pid, uintptr_t base) {
    static const uint8_t ORIG[VR_CAM_SITE_LEN] = {0x48, 0x8b, 0x83, 0x58, 0x02, 0x00, 0x00};
    const uintptr_t site = base + VR_VA_CAM_SITE, stub = base + VR_VA_CAM_STUB, slot = base + VR_VA_CAM_SLOT;
    uint8_t code[VR_CAM_STUB_LEN] = {0x48, 0x83, 0x3d, 0, 0, 0, 0, 0x00, 0x74, 0x06, 0xff, 0x25, 0, 0, 0, 0,
                                     0x48, 0x8b, 0x83, 0x58, 0x02, 0x00, 0x00, 0xe9, 0, 0, 0, 0};
    uint8_t jump[VR_CAM_SITE_LEN] = {0xe9, 0, 0, 0, 0, 0x90, 0x90};
    const int32_t r_cmp = (int32_t)((int64_t)slot - (int64_t)(stub + 8u));
    const int32_t r_jmp = (int32_t)((int64_t)slot - (int64_t)(stub + 16u));
    const int32_t r_back = (int32_t)((int64_t)(site + VR_CAM_SITE_LEN) - (int64_t)(stub + VR_CAM_STUB_LEN));
    const int32_t r_site = (int32_t)((int64_t)stub - (int64_t)(site + 5u));
    memcpy(code + 3, &r_cmp, 4);
    memcpy(code + 12, &r_jmp, 4);
    memcpy(code + 24, &r_back, 4);
    memcpy(jump + 1, &r_site, 4);
    uint8_t now_site[VR_CAM_SITE_LEN], now_stub[VR_CAM_STUB_LEN];
    uint64_t now_slot = 0;
    if (rd(pid, site, now_site, sizeof(now_site)) != 0 || rd(pid, stub, now_stub, sizeof(now_stub)) != 0 ||
        rd(pid, slot, &now_slot, 8) != 0) {
        out("head tracking: could not read the camera site: not installed\n");
        return;
    }
    int stub_free = 1;
    for (size_t i = 0; i < sizeof(now_stub); i++)
        stub_free = stub_free && now_stub[i] == 0;
    if (memcmp(now_site, ORIG, sizeof(ORIG)) != 0 || !stub_free || now_slot != 0) {
        out("head tracking: the camera site (%02x %02x %02x ..), its stub's room (%s) or slot (%#lx) is not as expected "
            "(another patch there?): not installed\n",
            now_site[0], now_site[1], now_site[2], stub_free ? "free" : "IN USE", (unsigned long)now_slot);
        return;
    }
    if (wr(pid, stub, code, sizeof(code)) != 0) {
        out("head tracking: could not write the camera stub: not installed\n");
        return;
    }
    const int stopped = (kill(pid, SIGSTOP) == 0);
    if (stopped)
        for (int i = 0; i < 50 && proc_stopped(pid) != 1; i++)
            sleep_ms(2);
    const int site_ok = wr(pid, site, jump, sizeof(jump)) == 0;
    if (stopped)
        for (int i = 0; i < 10; i++) {
            kill(pid, SIGCONT);
            sleep_ms(3);
            if (proc_stopped(pid) == 0)
                break;
        }
    const uint64_t magic = VR_CAM_OK_MAGIC;
    if (!site_ok || wr(pid, base + VR_VA_CAM_OK, &magic, 8) != 0) {
        out("head tracking: could not write the camera site%s: off\n", site_ok ? "'s marker" : "");
        return;
    }
    out("head tracking: camera hook in (site %#x -> stub %#x, slot %#x; the module arms it while "
        "/data/gta6-fg-vr-head exists)\n", VR_VA_CAM_SITE, VR_VA_CAM_STUB, VR_VA_CAM_SLOT);
}

static void av_gate_service(int game_running);

/* one GTA VI launch, from the launch hook to the module load; "gta6-fg: done" ends each launch's log */
static void one_launch(void) {
    const int m2 = m2inj_main();
    if (m2 == 2) {
        out("This is not the GTA VI build this was made for, or its code cave is in use (see the game check above): "
            "nothing was written into the game. It needs PPSA38500 v01.002.001 with no cave patches enabled.\n"
            "gta6-fg: done\n");
        return;
    }
    if (m2 != 0) {
        out("the launch hook did not complete (see the m2inj lines). Close the game: the next launch gets another try.\n"
            "gta6-fg: done\n");
        return;
    }
    const pid_t pid = find_game();
    const uintptr_t base = pid > 0 ? (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0) : 0;
    struct reg_shared rs;
    if (!base || rd(pid, base + VA_REG_DATA, &rs, sizeof(rs)) != 0 || rs.magic != REG_MAGIC || !rs.expanded) {
        out("the extra display buffers are not registered (pid %d, expanded %lu): frame generation cannot show its "
            "frames. Close the game: the next launch gets another try.\ngta6-fg: done\n",
            (int)pid, (unsigned long)(base ? rs.expanded : 0));
        return;
    }
    out("launch hooked: pid %d, %lu display buffers\n", (int)pid, (unsigned long)rs.final_count);
    watch_registrations(pid, base, "at launch"); /* item 62: the first one, as a baseline */
    if (!wait_for_world(pid, base)) {
        out("gta6-fg: done\n");
        return;
    }
    if (find_game() != pid) {
        out("the game restarted (pid changed) before frame generation loaded: the instance now running has no extra "
            "buffers. Frame generation comes on from the launch after it.\ngta6-fg: done\n");
        return;
    }
#if ONE_CONTROL
    out("CONTROL BUILD: the game reached its world with the launch hook in and none of our memory taken. Watching it "
        "for 60 s more; nothing is loaded.\n");
    for (int i = 0; i < 60 * 40 && proc_stopped(pid) >= 0; i++) {
        sleep_ms(25);
        poll_alloc_log(pid, base);
    }
    out("control: the game is %s\ngta6-fg: done\n", proc_stopped(pid) >= 0 ? "still running" : "gone");
#else
    watch_registrations(pid, base, "before the module load");
    if (rd(pid, base + VA_REG_DATA, &rs, sizeof(rs)) != 0 || !rs.expanded) {
        out("the game re-registered its display buffers without ours (registrations %lu): frame generation cannot "
            "show its frames. Close the game: the next launch gets another try.\ngta6-fg: done\n",
            (unsigned long)rs.seen_calls);
        return;
    }
    install_cam_hook(pid, base);
    const int r = m3b3c_main();
    watch_registrations(pid, base, "during the module load");
#if !ONE_60 /* the 30->60 module has no apply hook to publish the inputs */
    if (r == 0)
        report_inputs(pid, base);
#endif
    /* item 62: keep watching while the frame loop starts flipping our buffers; the module's PSVR2 thread starts
     * with the module and asks for the AV service within a second or two */
    for (int i = 0; i < ONE_REG_WATCH_S * 2 && proc_stopped(pid) >= 0; i++) {
        watch_registrations(pid, base, "after the module load");
        av_gate_service(1);
        sleep_ms(500);
    }
    {
        struct reg_shared rs;
        if (rd(pid, base + VA_REG_DATA, &rs, sizeof(rs)) == 0 && rs.magic == REG_MAGIC)
            out("registrations seen in total: %lu, ours appended to %lu of them\n", (unsigned long)rs.seen_calls,
                (unsigned long)rs.expand_count);
    }
    out("module loader returned %d\ngta6-fg: done\n", r);
#endif
}

/* The PSVR2 gate (VR-DESIGN.md §6 step 1, "Gate B"): SceSysAvControl.elf (image at VA 0x400000) decides which
 * process may take the headset. EnableVrMode asks it for layout 0 and, for a title whose TV output is not the
 * default format (GTA: 4K HDR 120 Hz), the state test at 0x4173fa falls through into "hdmi output is not default
 * format" (0x802a000b, which VideoOut reports as 0x80290019). The route that returns 0 is the "set 2port request"
 * branch, so the test becomes a jump to it. The other two sites are Ghost-VR's for this service on 13.60
 * (ps4/payload/main.c): the PS VR1 flag gate and checkVideoModeForChangeOutput. The module inside the game has no
 * kernel runtime, so it asks here with AV_REQ ("1" = ours, anything else = its own bytes) and reads AV_ACK
 * ("1" / "0" = done as asked, "x" = refused). The service is found by name each time; nothing on disk changes. */
#define AV_REQ "/data/gta6-fg-vr-av"
#define AV_ACK "/data/gta6-fg-vr-av-ok"
static const struct {
    uint64_t va;
    uint8_t len, orig[14], patch[14];
} g_av_sites[] = {
    {0x41739b, 6, {0x0f, 0x84, 0xfd, 0x00, 0x00, 0x00}, {0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00}},
    {0x431ed8, 7, {0x4c, 0x89, 0xe7, 0x4c, 0x89, 0xfe, 0xe8}, {0x31, 0xc0, 0xe9, 0x85, 0x00, 0x00, 0x00}},
    {0x4173fa, 14, {0x0f, 0xb6, 0x45, 0xc4, 0x24, 0xfd, 0x3c, 0x01, 0x0f, 0x85, 0x09, 0x02, 0x00, 0x00},
                        {0xe9, 0x12, 0x02, 0x00, 0x00, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90}},
};
static uint64_t g_av_dmap, g_av_cr3;
static int g_av_state = -1; /* what the service holds: 0 its own bytes, 1 ours, -1 not looked */

static pid_t av_pid(void) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t sz = 0;
    if (sysctl(mib, 4, NULL, &sz, NULL, 0) != 0)
        return -1;
    sz += sz / 4;
    uint8_t *buf = malloc(sz);
    if (!buf)
        return -1;
    pid_t found = -1;
    if (sysctl(mib, 4, buf, &sz, NULL, 0) == 0)
        for (uint8_t *p = buf; p < buf + sz;) {
            const struct kinfo_proc *ki = (const struct kinfo_proc *)p;
            if (ki->ki_structsize <= 0)
                break;
            p += ki->ki_structsize;
            if (strcmp(ki->ki_comm, "SceSysAvControl.elf") == 0) {
                found = ki->ki_pid;
                break;
            }
        }
    free(buf);
    return found;
}

/* the service's page tables, read through the kernel's direct map of physical memory */
static int av_rw(uint64_t va, uint8_t *buf, uint64_t len, int write) {
    uint64_t e = g_av_cr3;
    for (int shift = 39; shift >= 12; shift -= 9) {
        const uint64_t idx = (va >> shift) & 511;
        if (kernel_copyout((intptr_t)(g_av_dmap + (e & PG_FRAME) + idx * 8), &e, 8))
            return -1;
        if (!(e & PG_V))
            return -1;
        if ((e & PG_PS) || shift == 12) {
            const uint64_t size = 1ull << shift;
            const uint64_t pa = (e & PG_FRAME & ~(size - 1)) | (va & (size - 1));
            if (size - (va & (size - 1)) < len)
                return -1;
            return write ? kernel_copyin(buf, (intptr_t)(g_av_dmap + pa), len)
                         : kernel_copyout((intptr_t)(g_av_dmap + pa), buf, len);
        }
    }
    return -1;
}

/* 0 when every site holds our bytes (patch) or the service's own. Every site must hold one of the two before
 * any is written. */
static int av_set(int patch) {
    const pid_t pid = av_pid();
    const intptr_t proc = pid > 0 ? kernel_get_proc(pid) : 0;
    uint64_t vmspace = 0, pml4u = 0, cr3 = 0;
    if (!proc || kernel_copyout(proc + KERNEL_OFFSET_PROC_P_VMSPACE, &vmspace, 8) ||
        kernel_copyout(vmspace + KERNEL_OFFSET_VMSPACE_VM_PMAP + 0x20, &pml4u, 8) ||
        kernel_copyout(vmspace + KERNEL_OFFSET_VMSPACE_VM_PMAP + 0x28, &cr3, 8) || !pml4u || !cr3)
        return -1;
    g_av_dmap = pml4u - cr3;
    g_av_cr3 = cr3;
    for (size_t i = 0; i < 3; i++) { /* look before leaping */
        uint8_t cur[14];
        const uint8_t *mine = g_av_sites[i].patch, *own = g_av_sites[i].orig;
        if (av_rw(g_av_sites[i].va, cur, g_av_sites[i].len, 0) != 0 ||
            (memcmp(cur, own, g_av_sites[i].len) != 0 && memcmp(cur, mine, g_av_sites[i].len) != 0))
            return -1;
    }
    for (size_t i = 0; i < 3; i++) {
        uint8_t bytes[14], cur[14];
        const uint8_t *want = patch ? g_av_sites[i].patch : g_av_sites[i].orig;
        memcpy(bytes, want, g_av_sites[i].len);
        if (av_rw(g_av_sites[i].va, bytes, g_av_sites[i].len, 1) != 0 || av_rw(g_av_sites[i].va, cur, g_av_sites[i].len, 0) != 0 ||
            memcmp(cur, want, g_av_sites[i].len) != 0)
            return -1;
    }
    return 0;
}

static void av_ack(char c) {
    const int fd = open(AV_ACK, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd >= 0) {
        (void)!write(fd, &c, 1);
        close(fd);
    }
}

/* the game running: serve AV_REQ; not running: the service gets its bytes back */
static void av_gate_service(int game_running) {
    int want = 0;
    if (game_running) {
        const int fd = open(AV_REQ, O_RDONLY);
        if (fd >= 0) {
            char c = 0;
            if (read(fd, &c, 1) == 1 && c == '1')
                want = 1;
            close(fd);
        }
    }
    if (!game_running)
        (void)unlink(AV_REQ); /* a request from a session that is over may not patch the service */
    if (want == g_av_state || (!want && g_av_state == 0))
        return; /* nothing asked and nothing of ours in the service (a first look still puts its bytes back) */
    const int rc = av_set(want);
    g_av_state = rc == 0 ? want : -1;
    av_ack(rc == 0 ? (want ? '1' : '0') : 'x');
    out("gta6-fg: PSVR2 gate (SceSysAvControl) %s -> %s\n", want ? "patched" : "restored", rc == 0 ? "ok" : "FAILED");
}

int main(void) {
    signal(SIGPIPE, SIG_IGN); /* a dropped 9021 client must not kill us: we outlive it */
    (void)unlink(AV_REQ); /* no request from an earlier loader's session */
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(LOCK_PORT);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const int lock = socket(AF_INET, SOCK_DGRAM, 0); /* held until we exit */
    if (lock < 0 || bind(lock, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        printf("gta6-fg: already running - it sets frame generation up at every GTA VI launch. Nothing done.\n"
               "gta6-fg: done\n");
        return 0;
    }
    raise_rights();
#if ONE_TESTER
    if (!tester_dll_ok()) {
        out("gta6-fg: done\n");
        return 1;
    }
#endif
    for (int first = 1;; first = 0) {
        if (find_game() > 0) { /* at start, or the launch just handled: a launch is only catchable from its start */
            if (first) {
                printf("gta6-fg: GTA VI is running; frame generation is set up from its next launch\n");
                fflush(stdout);
            }
            while (find_game() > 0) {
                av_gate_service(1); /* the module's PSVR2 gate requests while the game runs */
                sleep_ms(250);
            }
            av_gate_service(0); /* the game is gone: SceSysAvControl gets its bytes back */
        }
        (void)unlink(LOG_PATH);
        g_reg_seen = 0;
        g_alloc_shown = 0;
        g_late_shown = 0;
        out("gta6-fg: one payload (" ONE_NAME ") - stays running; catches each launch, waits for the game world, "
            "loads frame generation\n");
        one_launch();
    }
}
