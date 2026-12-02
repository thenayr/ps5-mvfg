/* ps5fg.c - the one payload (2026-11-29, AI-assisted; HANDOFF item 54): m2inj + wait for the world + m3b3c.
 *
 * Owner flow: close the game, send ps5-fg.elf, launch the game, play. Frame generation comes on by itself once the game
 * draws its world (~5 s of it), the same moment the two-payload flow used ("in scene, send the module").
 *
 *   1. refuse if the game is already running: m2inj must catch the launch, and one module per launch (a second module
 *      wedges the console, HANDOFF operational rules);
 *   2. m2inj_main (part_m2inj.c = m2inj.c unchanged): hook the launch, append our 4 display buffers;
 *   3. check the combined registration succeeded (reg_shared.expanded) - else stop, nothing loaded;
 *   4. wait for the world: a 22-byte counting stub on the fallback upscaler's apply slot (vtable slot 13) - the game
 *      calls it only while it draws the world (not in menus or loading, HANDOFF item 53). ~16 calls/s for 5 s in a row
 *      = in the world. Then the slot is put back (mvview checks it holds the original) - the stub stays, unused;
 *   5. m3b3c_main (part_m3b3c.c = m3b3c.c unchanged): load the module into the same pid.
 * Progress: stdout/klog ("ps5-fg:") and /data/ps5-fg-loader.txt.
 */
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/sysctl.h>
#include <sys/user.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>
#include <ps5/mdbg.h>

#include "reg_shared.h"
#include "alloc_shared.h"

int m2inj_main(void);
extern int m2inj_wait_launch_s; /* m2inj.c: seconds to wait for the launch, < 0 = no limit */
int m3b3c_main(void);

#define TITLE_ID "PPSA38500"
#define AUTHID_DEBUGGER UINT64_C(0x4800000000010003)
#define VA_REG_DATA 0xe7c6000u            /* m2inj's reg_shared */
#define VA_APPLY_SLOT (0xa34c4e0u + 13u * 8u)      /* the fallback upscaler's vtable, slot 13 = apply (mvview.inc) */
#define VA_APPLY_ORIG 0x62eae60u
#define VA_APPLY_SLOT_PSSR (0xa34c440u + 13u * 8u) /* PSSR upscaler's vtable, slot 13 = apply (mvview.inc) */
#define VA_APPLY_ORIG_PSSR 0x62e6c60u
#define VA_STUB 0x8f6af80u                         /* fallback counting stub in the cave's gap after the reghook blob (0x8f6a000 + 3877 bytes; m2r/build.sh checks it ends before here) */
#define VA_STUB_PSSR 0x8f6afa0u                    /* PSSR counting stub in the cave's gap */
#define VA_STUB_END 0x8f6b000u                     /* m3b3c's threadblob starts here */
#define VA_ALLOC_DATA 0xe7c7000u          /* m3b3c's alloc_shared */
#define VA_EBOOT_END 0xe7c8000u
/* the stubs' call counter: in the free .bss past the module's published upscaler inputs (mvview.inc MV_PUB_ADDR
 * 0xe7c5500, 0xd8 bytes) and before reg_shared. Not the image's last 8 bytes: PS Patch System patches keep their data
 * there (Weather cycle + menu, Prone, First person FOV use 0xe7c7fe8..0xe7c7ffc), and their writes hid the calls. */
#define VA_COUNT 0xe7c5fe8u
#define LOG_PATH "/data/ps5-fg-loader.txt"
#define LOG_PREV "/data/ps5-fg-loader-prev.txt" /* the last report, kept when a new one starts (a crash before the module
                                                   * loaded leaves its code-area lines there) */
/* the auto-launcher (native/auto) writes AUTOARM_FLAG right before it sends this payload with the game closed: then the
 * launch is awaited with no time limit. ARMED_LOCK holds the pid of the payload that is waiting, so a second one (a
 * manual send while the launcher has one armed) refuses instead of hooking the same launch twice. */
#define AUTOARM_FLAG "/data/ps5-fg-autoarm"
#define ARMED_LOCK "/data/ps5-fg-armed.pid"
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
#ifndef ONE_DIAG
#define ONE_DIAG 0 /* build.sh DIAG=1: a fingerprint mismatch is a warning, not a stop */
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
#if ONE_DIAG
#define ONE_NAME ONE_NAME_T ", DIAGNOSTIC (version check is a warning)"
#else
#define ONE_NAME ONE_NAME_T
#endif
#define WORLD_SAMPLE_MS 500
#define WORLD_MIN_CALLS 8   /* per sample: >= 16 calls/s (the game runs ~40) */
#define WORLD_SAMPLES 10    /* in a row: 5 s of world */
#define WORLD_MAX_S (30 * 60)

_Static_assert(0xe7c5500u + 0xd8u <= VA_COUNT && VA_COUNT + 8u <= VA_REG_DATA,
               "the stub counter is not between the published inputs and reg_shared");
#define STUB_LEN 21u /* lock inc [counter] (8) + movabs r11, orig (10) + jmp r11 (3) */
_Static_assert(VA_STUB + STUB_LEN <= VA_STUB_PSSR && VA_STUB_PSSR + STUB_LEN <= VA_STUB_END,
               "stubs do not fit the cave gap");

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
    klog_printf("ps5-fg: %s", line);
    const int fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0777);
    if (fd >= 0) {
        (void)write(fd, line, strlen(line));
        close(fd);
    }
}
/* m2inj's lines (part_m2inj.c, M2INJ_LOG): into the loader log as well, marked as m2inj's - they used to reach only
 * klog, so "see the m2inj lines" pointed at something most players cannot read */
void one_log_line(const char *line);
void one_log_line(const char *line) {
    const int fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0777);
    if (fd < 0)
        return;
    if (strncmp(line, "m2inj:", 6) != 0)
        (void)!write(fd, "m2inj: ", 7);
    (void)!write(fd, line, strlen(line));
    close(fd);
}
/* the module loader's (m3b3c) lines in the loader log too: its verdict used to reach the kernel log only */
void one_log_module(const char *line);
void one_log_module(const char *line) {
    const int fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0777);
    if (fd < 0)
        return;
    (void)!write(fd, "module: ", 8);
    (void)!write(fd, line, strlen(line));
    close(fd);
}
/* an on-screen notification (as the auto-launcher's) */
typedef struct notify_request {
    char useless1[45];
    char message[3075];
} notify_request_t;
int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);
static void notify(const char *msg) {
    notify_request_t req;
    memset(&req, 0, sizeof(req));
    snprintf(req.message, sizeof(req.message), "%s", msg);
    (void)sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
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
    if (kernel_proc_copyin(pid, src, (intptr_t)addr, n) == 0 && rd(pid, addr, back, n) == 0 && memcmp(back, src, n) == 0)
        return 0;
    if (mdbg_copyin(pid, src, (intptr_t)addr, n) == 0 && rd(pid, addr, back, n) == 0 && memcmp(back, src, n) == 0)
        return 0;
    return -1;
}
/* 8-byte pointers the game reads (GOT / vtable slots): written with the game stopped, as m2inj's set_got.
 * If rollback is non-NULL and a later write fails, any earlier writes are restored inside the same stop. */
static int set_ptrs(pid_t pid, size_t n, const uintptr_t *at, const uint64_t *value, const uint64_t *rollback) {
    const int stopped = (kill(pid, SIGSTOP) == 0);
    if (stopped)
        for (int i = 0; i < 50 && proc_stopped(pid) != 1; i++)
            sleep_ms(2);
    int r = 0;
    size_t done = 0;
    for (size_t k = 0; k < n; k++) {
        if (wr(pid, at[k], &value[k], 8) != 0) {
            r = -1;
            if (rollback) {
                for (size_t j = 0; j < done; j++)
                    (void)wr(pid, at[j], &rollback[j], 8);
                break;
            }
        } else {
            done++;
        }
    }
    if (stopped)
        for (int i = 0; i < 10; i++) {
            kill(pid, SIGCONT);
            sleep_ms(3);
            if (proc_stopped(pid) == 0)
                break;
        }
    return r;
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
static void watch_registrations(pid_t pid, uintptr_t base, const char *when) {
    struct reg_shared rs;
    if (rd(pid, base + VA_REG_DATA, &rs, sizeof(rs)) != 0 || rs.magic != REG_MAGIC || rs.seen_calls == g_reg_seen)
        return;
    out("registration #%lu (%s): handle %#lx set %lu start %lu count %lu attr %#lx | ours: expanded %lu at index %lu, "
        "total %lu, appended to %lu registration(s) so far (last rc %ld)\n",
        (unsigned long)rs.seen_calls, when, (unsigned long)rs.last[0], (unsigned long)rs.last[1],
        (unsigned long)rs.last[2], (unsigned long)rs.last[3], (unsigned long)rs.last[4], (unsigned long)rs.expanded,
        (unsigned long)rs.our_start, (unsigned long)rs.final_count, (unsigned long)rs.expand_count,
        (long)rs.expand_rc);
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

#include "locks.inc" /* the lock files, with the owner's start time (shared with the auto-launcher) */
static int one_cave_compute(pid_t pid, uintptr_t base); /* cave.inc: where our code goes (checks.inc asks it) */
#include "checks.inc"
#include "patches.inc" /* the game patches of patches/PPSA38500.xml, applied at launch when switched on */
#include "cave.inc"    /* v0.6: our code's place in the text padding, around other mods already there */
#if !ONE_60 && !ONE_CONTROL
#include "sensors.inc" /* the stats overlay's readings (the auto-launcher's, or ours: stay_for_sensors) */
#endif

#if !ONE_60 && !ONE_CONTROL
#include "inputs_report.inc"
#endif

/* The launch hook's second-allocator log (reghook.c hook2: every direct-memory request the game makes through that
 * import after its registration, its result and the largest free run left), printed as it grows - if the game dies
 * at start-up, the last lines say on which request. Also the hook's own late allocation (module region + pool).
 * (avail_size / avail_phys are swapped in the struct: see m2inj's dms probe line.) */
static void poll_alloc_log(pid_t pid, uintptr_t base) {
    static struct reg_shared rs;
    static uint64_t shown = 0;
    static int late_shown = 0;
    if (rd(pid, base + VA_REG_DATA, &rs, sizeof(rs)) != 0 || rs.magic != REG_MAGIC)
        return;
    const uint64_t n = rs.h2_n > 64 ? 64 : rs.h2_n;
    for (; shown < n; shown++) {
        const struct h2_ent *x = &rs.h2[shown];
        out("  game alloc #%lu: %lu MiB (%#lx) type %d in [%#lx, %#lx) -> rc %#x phys %#lx; then largest free run "
            "%lu MiB at %#lx (rc %#lx)\n",
            (unsigned long)shown, (unsigned long)(x->size >> 20), (unsigned long)x->size, (int)x->type,
            (unsigned long)x->start, (unsigned long)x->end, (unsigned)x->rc, (unsigned long)x->phys,
            (unsigned long)((uint64_t)x->avail_phys >> 20), (unsigned long)x->avail_size,
            (unsigned long)(uint64_t)x->avail_rc);
    }
    if (rs.late_done && !late_shown) {
        late_shown = 1;
        out("  our late allocation (after the game's big block): module region rc %#lx map %#lx at %#lx; pool rc %#lx "
            "map %#lx at %#lx (%lu MiB, phys %#lx)\n",
            (unsigned long)(uint64_t)rs.mod_alloc_rc, (unsigned long)(uint64_t)rs.mod_map_rc,
            (unsigned long)rs.mod_region, (unsigned long)(uint64_t)rs.pool_alloc_rc,
            (unsigned long)(uint64_t)rs.pool_map_rc, (unsigned long)rs.pool_base, (unsigned long)(rs.pool_bytes >> 20),
            (unsigned long)rs.pool_phys);
    }
}

static int install_count_stub(pid_t pid, uintptr_t stub, uintptr_t count, uintptr_t orig) {
    uint8_t gap[STUB_LEN];
    if (rd(pid, stub, gap, sizeof(gap)) != 0) {
        out("could not read the cave gap at %#lx: stopping\n", (unsigned long)stub);
        return -1;
    }
    for (size_t i = 1; i < sizeof(gap); i++)
        if (gap[i] != gap[0]) {
            out("the cave gap at %#lx is not empty padding: stopping\n", (unsigned long)stub);
            return -1;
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
        return -1;
    const int32_t rel32 = (int32_t)rel;
    memcpy(code + 4, &rel32, 4);
    const uint64_t o64 = orig;
    memcpy(code + 10, &o64, 8);
    return wr(pid, stub, code, sizeof(code));
}

/* 1 = the game is drawing its world; 0 = gave up (the game ended, timed out, or the stub could not go in) */
static int wait_for_world(pid_t pid, uintptr_t base) {
    const uintptr_t count = base + VA_COUNT;
    const uintptr_t slots[2] = {base + VA_APPLY_SLOT, base + VA_APPLY_SLOT_PSSR};
    const uintptr_t origs[2] = {base + VA_APPLY_ORIG, base + VA_APPLY_ORIG_PSSR};
    const uintptr_t stub0 = one_cave_stubs(pid, base); /* cave.inc: usually base + VA_STUB */
    if (!stub0) {
        out("no place for the world-wait counters in the game's code area: stopping\n");
        return 0;
    }
    const uintptr_t stubs[2] = {stub0, stub0 + (VA_STUB_PSSR - VA_STUB)};
    const char *names[2] = {"fallback", "PSSR"};
    int hooked[2] = {0, 0};
    const uint64_t zero = 0;
    if (wr(pid, count, &zero, 8) != 0) {
        out("could not zero the counting slot: stopping\n");
        return 0;
    }
    uintptr_t h_at[2];
    uint64_t h_val[2], r_val[2];
    size_t nh = 0;
    for (int k = 0; k < 2; k++) {
        uint64_t cur = 0;
        if (rd(pid, slots[k], &cur, 8) != 0 || cur != origs[k]) {
            out("  %s apply slot holds %#lx (expected %#lx): skipping\n", names[k], (unsigned long)cur,
                (unsigned long)origs[k]);
            continue;
        }
        if (install_count_stub(pid, stubs[k], count, origs[k]) != 0) {
            out("could not write %s counting stub: stopping\n", names[k]);
            return 0;
        }
        h_at[nh] = slots[k];
        h_val[nh] = stubs[k];
        r_val[nh] = origs[k];
        nh++;
        hooked[k] = 1;
    }
    if (nh == 0) {
        out("neither fallback nor PSSR apply slot matched expected original: stopping\n");
        return 0;
    }
    if (set_ptrs(pid, nh, h_at, h_val, r_val) != 0) {
        out("could not point upscaler apply slot(s) at counting stub(s): stopping\n");
        return 0;
    }
    out("waiting for the game world (counting upscaler calls: fallback=%d PSSR=%d; menus and loading do not call it)...\n",
        hooked[0], hooked[1]);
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
    if (set_ptrs(pid, nh, h_at, r_val, NULL) != 0) {
        out("WARNING: could not put upscaler apply slot(s) back: not loading (mvview would refuse it)\n");
        return 0;
    }
    sleep_ms(200);
    if (!world)
        out("no world after %d min: stopping, nothing loaded (slots restored)\n", WORLD_MAX_S / 60);
    else
        out("in the world (upscaler calls %lu); slots restored -> loading frame generation\n", (unsigned long)calls);
    return world;
}

static pid_t armed_lock_pid(void) {
    char b[16] = {0};
    const int fd = open(ARMED_LOCK, O_RDONLY);
    if (fd < 0)
        return 0;
    (void)!read(fd, b, sizeof(b) - 1);
    close(fd);
    return (pid_t)atoi(b);
}
static void drop_armed_lock(void) {
    if (armed_lock_pid() == getpid())
        (void)unlink(ARMED_LOCK);
}
/* 1 = this payload is the armed one; 0 = another live payload already waits for the launch (locks.inc: a lock left
 * from before a console restart names no owner, even when its pid is in use again) */
static int take_armed_lock(pid_t *other) {
    const pid_t p = lock_owner(ARMED_LOCK, NULL);
    if (p > 0 && p != getpid()) {
        *other = p;
        return 0;
    }
    lock_write(ARMED_LOCK);
    atexit(drop_armed_lock);
    return 1;
}

/* The module's stats overlay needs readings the game process may not take (sensors.inc). The auto-launcher samples them
 * when it runs; sent on its own, this payload stays while the game runs and samples them itself - no longer the armed
 * payload (the lock is dropped, so a later send or the launcher arms the next launch as usual). */
#if !ONE_60 && !ONE_CONTROL
static pid_t g_sensors_pid;
static pthread_t g_sensors_th;
static int g_sensors_on;
static void *sensors_loop(void *arg) {
    (void)arg;
    int logged = 0;
    while (lock_proc_start(g_sensors_pid) >= 0) { /* the game runs (locks.inc: no shared buffer, unlike proc_stopped) */
        sleep_ms(1000);
        if (!sensors_wanted() || sensors_launcher_running()) {
            sensors_reset();
            continue;
        }
        char diag[384];
        sensors_sample(diag, sizeof(diag));
        if (logged++ == 2) /* once, with the CPU use known */
            out("sensors: %s", diag);
    }
    out("stats overlay: the game closed - the sensor readings stop\n");
    return NULL;
}
/* right after a good module load, so the overlay has its readings from the start (a thread: the registration watch
 * below goes on meanwhile) */
static void sensors_start(pid_t pid) {
    if (sensors_launcher_running())
        return;
    drop_armed_lock();
    sensors_resolve();
    g_sensors_pid = pid;
    g_sensors_on = pthread_create(&g_sensors_th, NULL, sensors_loop, NULL) == 0;
    out("stats overlay: no auto-launcher running - this payload %s the sensors while the game runs\n",
        g_sensors_on ? "stays and reads" : "could not start a thread to read");
}
/* then this payload stays until the game closes */
static void sensors_finish(void) {
    if (g_sensors_on)
        pthread_join(g_sensors_th, NULL);
}
#endif
/* the live switches in /data that are not the normal settings: diagnostics that change what frame generation does
 * (nohudextra, hidegens, off, testpad, keep-pssr, ...). A forgotten one cost several test rounds (an 11.60 session's HUD
 * rules were off for days), so they are listed at every start. Not listed (v0.5.1): what the in-game menu writes - the
 * players' own settings - and the files the launcher and the payload keep there. */
static int switch_is_normal(const char *sw) {
    static const char *const SAME[] = {"mvfg", "lsfg", "gens0", "gens1", "huddetect", "hudalways", "nostale", "nocut",
                                       "nohudmask", "lsfg-hdr", "stats", "nosuspend", "patches", "loader.txt",
                                       "loader-prev.txt", "auto.txt", "auto.pid", "autoarm", "armed.pid", "events.txt",
                                       "sensors.txt", "m2inj.txt", "preset-list.txt", "presets"};
    static const char *const START[] = {"flow", "patch-", "xml-"};
    for (size_t i = 0; i < sizeof(SAME) / sizeof(SAME[0]); i++)
        if (!strcmp(sw, SAME[i]))
            return 1;
    for (size_t i = 0; i < sizeof(START) / sizeof(START[0]); i++)
        if (!strncmp(sw, START[i], strlen(START[i])))
            return 1;
    return 0;
}
static void report_switches(void) {
    DIR *d = opendir("/data");
    if (!d)
        return;
    char list[512];
    size_t n = 0;
    list[0] = 0;
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
        const char *name = e->d_name;
        if (strncmp(name, "ps5-fg-", 7) != 0)
            continue;
        const char *sw = name + 7;
        if (switch_is_normal(sw))
            continue;
        const int k = snprintf(list + n, sizeof(list) - n, " %s", sw);
        if (k > 0 && (size_t)k < sizeof(list) - n)
            n += (size_t)k;
    }
    closedir(d);
    if (n)
        out("NOTE: diagnostic switches are set in /data (ps5-fg-*):%s - remove them with setup_console.py --flags clear "
            "<name> unless you mean to test them\n", list);
}

int main(void) {
    proc_set_name(ONE_PROC_NAME); /* listed (and endable) in a payload manager; how a newer send finds this one */
    signal(SIGPIPE, SIG_IGN); /* a dropped 9021 client must not kill us mid-run */
    (void)rename(LOG_PATH, LOG_PREV); /* the last report kept aside, this one starts fresh */
    out("ps5-fg: one payload (" ONE_NAME ") - catch the launch, wait for the game world, load frame generation\n");
    raise_rights();
    report_switches();
#if ONE_TESTER
    if (!tester_dll_ok()) {
        out("ps5-fg: done\n");
        return 1;
    }
#endif
    if (find_game() > 0) {
        out("the game is already running. Close it first, send this again, then launch it (the extra display buffers can "
            "only be added at launch). Nothing done.\nps5-fg: done\n");
        return 1;
    }
    /* a payload from an earlier send still waiting for the launch: this newer one replaces it (the game is closed,
     * checked above, so it has written nothing into the game yet) */
    if (kill_named(ONE_PROC_NAME) > 0) {
        usleep(300000);
        out("replaced an earlier payload that was waiting for the launch\n");
    }
    pid_t other = 0;
    if (!take_armed_lock(&other)) {
        out("another ps5-fg payload (pid %d) is already waiting for the launch: nothing done\nps5-fg: done\n", (int)other);
        return 1;
    }
    if (unlink(AUTOARM_FLAG) == 0) {
        m2inj_wait_launch_s = -1;
        out("armed by the auto-launcher: launch the game whenever you like\n");
    }
    const int m2 = m2inj_main();
    if (m2 == 3) { /* m2inj: no profile - the firmware version could not be read (or a FW_REFUSE_UNKNOWN build) */
        const uint32_t fw = kernel_get_fw_version();
        char msg[160];
        if (!(fw & 0xffff0000u)) {
            out("The firmware version could not be read (%#x), so nothing was written into the game. Please report it "
                "with this file.\nps5-fg: done\n", fw);
            snprintf(msg, sizeof(msg), "Frame generation: the firmware version could not be read.\nNothing was changed.");
        } else {
            out("This build refuses untested firmware (%#x has no row in fw_profiles.h). Nothing was written into the "
                "game. To help add it, run fwprobe.elf twice and post both /data/ps5-fwprobe-*.txt files (README, \"To "
                "add one\").\nps5-fg: done\n", fw);
            snprintf(msg, sizeof(msg), "Frame generation: firmware %x.%02x is not supported by this build.\nNothing was "
                     "changed.", (fw >> 24) & 0xff, (fw >> 16) & 0xff);
        }
        notify(msg);
        return 1;
    }
    if (m2 == 2) {
        out("The game check refused it (the \"game check\" and \"code area\" lines above say why): nothing was written.\n"
            "Close the game and send this again after a fresh launch.\nps5-fg: done\n");
        return 1;
    }
    if (m2 != 0) {
        out("the launch hook did not complete (see the m2inj lines). Close the game and send this again.\n"
            "ps5-fg: done\n");
        return 1;
    }
    const pid_t pid = find_game();
    const uintptr_t base = pid > 0 ? (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0) : 0;
    struct reg_shared rs;
    /* the hook finishes the combined registration on the game's thread; give it a moment instead of a single read */
    for (int i = 0; base && i < 400; i++) {
        if (rd(pid, base + VA_REG_DATA, &rs, sizeof(rs)) == 0 && rs.magic == REG_MAGIC && rs.expanded)
            break;
        sleep_ms(25);
    }
    if (!base || rd(pid, base + VA_REG_DATA, &rs, sizeof(rs)) != 0 || rs.magic != REG_MAGIC || !rs.expanded) {
        out("the extra display buffers are not registered (pid %d, expanded %lu): frame generation cannot show its "
            "frames. Close the game and send this again.\nps5-fg: done\n",
            (int)pid, (unsigned long)(base ? rs.expanded : 0));
        return 1;
    }
    out("launch hooked: pid %d, %lu display buffers\n", (int)pid, (unsigned long)rs.final_count);
    watch_registrations(pid, base, "at launch"); /* item 62: the first one, as a baseline */
    if (!wait_for_world(pid, base)) {
        out("ps5-fg: done\n");
        return 1;
    }
    if (find_game() != pid) {
        out("the game restarted (pid changed): its new instance has no extra buffers. Close it, send this again.\n"
            "ps5-fg: done\n");
        return 1;
    }
#if ONE_CONTROL
    out("CONTROL BUILD: the game reached its world with the launch hook in and none of our memory taken. Watching it "
        "for 60 s more; nothing is loaded.\n");
    for (int i = 0; i < 60 * 40 && proc_stopped(pid) >= 0; i++) {
        sleep_ms(25);
        poll_alloc_log(pid, base);
    }
    out("control: the game is %s\nps5-fg: done\n", proc_stopped(pid) >= 0 ? "still running" : "gone");
    return 0;
#else
    watch_registrations(pid, base, "before the module load");
    const int r = m3b3c_main();
    watch_registrations(pid, base, "during the module load");
    /* the loader's verdict, in words (its own lines above are marked "module:") */
    if (r == 5)
        out("The module started in the game, but its marker file in /data is missing: on this console the game seems unable "
            "to WRITE /data. Frame generation may still run, but its log (ps5-worker.txt), the menu's settings and the "
            "overlay need /data. Please report your jailbreak / HEN with this file.\n");
    else if (r == 4)
        out("The module started in the game but its start-up failed (see the module_start line above): frame generation "
            "is not running.\n");
    else if (r == 6)
        out("The module did not finish starting within 6 minutes: frame generation is not running.\n");
    else if (r != 0)
        out("The module was not started (see the module: lines above): frame generation is not running.\n");
#if !ONE_60 /* the 30->60 module has no overlay */
    if (r == 0 || r == 5)
        sensors_start(pid);
#endif
#if !ONE_60 /* the 30->60 module has no apply hook to publish the inputs */
    if (r == 0 || r == 5)
        report_inputs(pid, base);
#endif
    /* item 62: keep watching while the frame loop starts flipping our buffers */
    for (int i = 0; i < ONE_REG_WATCH_S * 2 && proc_stopped(pid) >= 0; i++) {
        watch_registrations(pid, base, "after the module load");
        sleep_ms(500);
    }
    {
        struct reg_shared rs;
        if (rd(pid, base + VA_REG_DATA, &rs, sizeof(rs)) == 0 && rs.magic == REG_MAGIC)
            out("registrations seen in total: %lu, ours appended to %lu of them (last rc %ld)\n",
                (unsigned long)rs.seen_calls, (unsigned long)rs.expand_count, (long)rs.expand_rc);
    }
    out("module loader returned %d\nps5-fg: done\n", r);
#if !ONE_60
    sensors_finish();
#endif
    return r;
#endif
}
