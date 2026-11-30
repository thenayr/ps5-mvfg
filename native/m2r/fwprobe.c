/* fwprobe.c - READ-ONLY firmware probe: what a new row in fw_profiles.h needs to know, measured on the console.
 *
 * It never writes into the game, never stops it and installs nothing: every access to the game is an mdbg read.
 * The only files it writes are its own, in /data: the logs above (collect_logs.py picks them up) and
 * gta6-fwprobe-history.txt (the allocator address per run, so a second run can tell whether it is stable), and,
 * when the game check fails, gta6-fwprobe-regions.txt (the checked code bytes, for native/tools/fp_solve.c).
 * It works on any firmware - also one fw_profiles.h has no row for - and ends with a row to paste there.
 *
 * Standalone: no PC needed. Close GTA VI, run fwprobe.elf from your payload manager (or send it to port 9021),
 * launch GTA VI within 5 minutes when the notification says so, and wait for the "fwprobe: done" notification
 * (about 4 minutes after the launch: load your save into the world meanwhile). The game runs normally; nothing is added to it. Results stay on the console:
 *   /data/gta6-fwprobe-<date>-<time>.txt  this run (one file per run, kept)
 *   /data/gta6-fwprobe.txt                a copy of the latest run
 * (stdout too, for send_payload.py / a loader that shows output).
 *
 * What it answers:
 *   1. the firmware as the payloads see it (kernel_get_fw_version) and the fw_profiles.h row it selects;
 *   2. the game check: the same code fingerprint and cave test the one payload runs before it writes anything;
 *   3. the second allocator's GOT slot (eboot+REG_VA_GOT2) at the moment m2inj would arm (RegisterBuffers2's GOT
 *      linked): empty, lazy (and whether the lazy value is eboot+REG_VA_GOT2_LAZY), or resolved - and every change
 *      after it, with the time since the arm moment;
 *   4. where the memory functions the hooks call really are in the game process, which one the slot resolves to,
 *      and whether 13.00's 0x800299610 is any of them (or even mapped) on this firmware;
 *   5. that every function m2inj needs resolves (it waits forever for a missing one).
 */
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/sysctl.h>
#include <sys/user.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>
#include <ps5/mdbg.h>

#include "reg_shared.h"
#include "fw_profiles.h"
#include "../one/fingerprint.h"

#define TITLE_ID "PPSA38500"
#define AUTHID_DEBUGGER UINT64_C(0x4800000000010003)
#define VA_REG_STUB 0x8f678e0u /* m2inj.c */
#define VA_REG_GOT 0xa3eaa28u
#define VA_SF_STUB 0x8f69210u  /* m3b3c.c */
#define VA_SF_GOT 0xa3eb6c0u
#define ALLOC2_13_00 UINT64_C(0x800299610)
/* the upscaler the frame generation reads its motion vectors from (native/m3b3/mvview.inc) */
#define VA_ACTIVE_UPSCALER 0xb3d2138u  /* pointer to the upscaler the game uses */
#define VA_OBJ_FALLBACK 0xb3d2db0u     /* the fallback upscaler (13.00: PSSR stubbed off by the backport) */
#define VA_VT_FALLBACK 0xa34c4e0u      /* its vtable */
#define VA_PSSR_STUB 0x8f67550u        /* the PSSR availability check's PLT stub (fingerprinted) */
#define LOG_PATH "/data/gta6-fwprobe.txt" /* the latest run */
#define REGIONS_PATH "/data/gta6-fwprobe-regions.txt" /* the fingerprinted bytes, one hex line per region */
#define HISTORY_PATH "/data/gta6-fwprobe-history.txt" /* "<fw> <allocator address>" per run, to see if it is stable */
#define POLL_MS 30
#define WAIT_LAUNCH_S 300 /* from the payload menu to the game by hand */
#define WATCH_S 240 /* long enough to load a save into the world: the upscaler is chosen for world rendering */

typedef struct app_info {
    uint32_t app_id;
    uint64_t unknown1;
    uint32_t app_type;
    char title_id[10];
    char unknown2[0x3c];
} app_info_t;
int sceKernelGetAppInfo(pid_t pid, app_info_t *info);

/* on-screen notification (ps5-payload-sdk samples/hello_world) */
typedef struct notify_request {
    char useless1[45];
    char message[3075];
} notify_request_t;
int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);
static void notify(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void notify(const char *fmt, ...) {
    notify_request_t req;
    memset(&req, 0, sizeof(req));
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(req.message, sizeof(req.message), fmt, ap);
    va_end(ap);
    (void)sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

static char g_run_path[96]; /* /data/gta6-fwprobe-<date>-<time>.txt */
static void append(const char *path, const char *line) {
    const int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0777);
    if (fd >= 0) {
        (void)write(fd, line, strlen(line));
        close(fd);
    }
}
static void out(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void out(const char *fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fputs(line, stdout);
    fflush(stdout);
    klog_printf("fwprobe: %s", line);
    append(LOG_PATH, line);
    if (g_run_path[0])
        append(g_run_path, line);
}
static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}
static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
/* our own credentials only (mdbg reads need the debugger authid); the game's are not touched */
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
static int rd(pid_t pid, uintptr_t addr, void *dst, size_t n) {
    memset(dst, 0, n);
    return mdbg_copyout(pid, (intptr_t)addr, dst, n);
}
static uintptr_t lib_sym(pid_t pid, const char *const *libs, int nlibs, const char *sym, const char **lib_out) {
    for (int i = 0; i < nlibs; i++) {
        uint32_t h = 0;
        if (kernel_dynlib_handle(pid, libs[i], &h) == 0) {
            const intptr_t a = kernel_dynlib_dlsym(pid, h, sym);
            if (a) {
                if (lib_out)
                    *lib_out = libs[i];
                return (uintptr_t)a;
            }
        }
    }
    return 0;
}

/* the one payload's game check (native/one/checks.inc), read-only */
static int game_check(pid_t pid, uintptr_t base) {
    static uint8_t buf[0x1000];
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t r = 0; r < sizeof(FP_REGIONS) / sizeof(FP_REGIONS[0]); r++)
        for (uint32_t off = 0; off < FP_REGIONS[r].len; off += (uint32_t)sizeof(buf)) {
            const uint32_t left = FP_REGIONS[r].len - off;
            const uint32_t n = left < sizeof(buf) ? left : (uint32_t)sizeof(buf);
            if (rd(pid, base + FP_REGIONS[r].va + off, buf, n) != 0) {
                out("  game check: could not read the game's code at %#x\n", FP_REGIONS[r].va + off);
                return 0;
            }
            for (uint32_t i = 0; i < n; i++)
                h = (h ^ buf[i]) * 0x100000001b3ull;
        }
    /* the text's spare room: who uses which part (non-zero runs, gaps under 16 merged), named when they match a known
     * other mod (VI-Patch for 01.002.001, github.com/ZiZc3/VI-Patch src/patches.h); ours must be free */
    static const struct { uint32_t va, len; const char *who; } KNOWN[] = {
        {0x8f692e0, 156, "VI-Patch First person"},
        {0x8f69400, 381, "VI-Patch Unlock hidden settings (payload)"},
        {0x8f69580, 378, "VI-Patch No clothing"},
        {0x8f69700, 233, "VI-Patch Mandy / Vicky"},
        {0x8f69800, 893, "VI-Patch No clothing"},
        {0x8f69b80, 1127, "VI-Patch Mandy / Vicky"},
        {0x8f6a000, 501, "VI-Patch No clothing"},
        {0x8f6a220, 76, "VI-Patch Ultrawide 21:9 / 32:9"},
        {0x8f6a270, 302, "VI-Patch FOV (payload)"},
        {0x8f6a39e, 88, "VI-Patch No clothing"},
        {0x8f6a400, 506, "VI-Patch Weather fix"},
        {LAYOUT_CODE_A, LAYOUT_CODE_A_END - LAYOUT_CODE_A, "the frame generation (reghook, SetFlip hook)"},
        {0x8f6b880, 274, "VI-Patch Unlock hidden settings (payload)"},
        {LAYOUT_CODE_B, LAYOUT_CODE_B_END - LAYOUT_CODE_B, "the frame generation (thread, world-wait stub)"},
        {0x8f6bfa8, 80, "VI-Patch FOV (payload)"},
    };
    static uint8_t cave[FP_PAD_END - FP_PAD_VA];
    int cave_ok = rd(pid, base + FP_PAD_VA, cave, sizeof(cave)) == 0;
    for (uint32_t va = LAYOUT_CODE_A; va < LAYOUT_CODE_B_END && cave_ok; va++)
        if ((va < LAYOUT_CODE_A_END || va >= LAYOUT_CODE_B) && cave[va - FP_PAD_VA])
            cave_ok = 0;
    out("  code fingerprint %016lx (expected %016lx), frame generation's code ranges %s\n", (unsigned long)h,
        (unsigned long)FP_HASH, cave_ok ? "free" : "NOT FREE");
    for (uint32_t i = 0; i < sizeof(cave);) {
        if (!cave[i]) {
            i++;
            continue;
        }
        uint32_t j = i, zeros = 0;
        for (uint32_t k = i; k < sizeof(cave) && zeros < 16; k++) {
            zeros = cave[k] ? 0 : zeros + 1;
            if (cave[k])
                j = k + 1;
        }
        const char *who = 0;
        for (size_t k = 0; k < sizeof(KNOWN) / sizeof(KNOWN[0]); k++)
            if (FP_PAD_VA + i < KNOWN[k].va + KNOWN[k].len && KNOWN[k].va < FP_PAD_VA + j)
                who = KNOWN[k].who;
        out("    in use: %#x..%#x (%u bytes)%s%s\n", FP_PAD_VA + i, FP_PAD_VA + j, j - i, who ? " = " : "",
            who ? who : " (unknown)");
        i = j;
    }
    if (!cave_ok)
        out("    something sits where the frame generation's code goes: turn that patch off to use frame generation\n");
    if (h != FP_HASH) {
        /* per region, so a mismatch says which part differs (e.g. only the backport's patch) */
        for (size_t r = 0; r < sizeof(FP_REGIONS) / sizeof(FP_REGIONS[0]); r++) {
            uint64_t rh = 0xcbf29ce484222325ull;
            for (uint32_t off = 0; off < FP_REGIONS[r].len; off += (uint32_t)sizeof(buf)) {
                const uint32_t left = FP_REGIONS[r].len - off;
                const uint32_t n = left < sizeof(buf) ? left : (uint32_t)sizeof(buf);
                rd(pid, base + FP_REGIONS[r].va + off, buf, n);
                for (uint32_t i = 0; i < n; i++)
                    rh = (rh ^ buf[i]) * 0x100000001b3ull;
            }
            out("    region %#x +%#x: %016lx\n", FP_REGIONS[r].va, FP_REGIONS[r].len, (unsigned long)rh);
        }
        /* the raw bytes, for native/tools/fp_solve (finds which region differs, and the patch that would match) */
        (void)unlink(REGIONS_PATH);
        const int rf = open(REGIONS_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0777);
        if (rf >= 0) {
            static char hx[2 * 0x1000 + 2];
            for (size_t r = 0; r < sizeof(FP_REGIONS) / sizeof(FP_REGIONS[0]); r++) {
                for (uint32_t off = 0; off < FP_REGIONS[r].len; off += (uint32_t)sizeof(buf)) {
                    const uint32_t left = FP_REGIONS[r].len - off;
                    const uint32_t n = left < sizeof(buf) ? left : (uint32_t)sizeof(buf);
                    rd(pid, base + FP_REGIONS[r].va + off, buf, n);
                    for (uint32_t i = 0; i < n; i++)
                        snprintf(hx + 2 * i, 3, "%02x", buf[i]);
                    (void)write(rf, hx, 2 * n);
                }
                (void)write(rf, "\n", 1);
            }
            close(rf);
            out("    raw region bytes saved: %s\n", REGIONS_PATH);
        }
        uint8_t b[16];
        rd(pid, base + 0x8f67550u, b, 16);
        out("    backport-patched PSSR check bytes:");
        for (int i = 0; i < 16; i++)
            out(" %02x", b[i]);
        out("\n");
    }
    return h == FP_HASH && cave_ok;
}

/* a PLT stub "jmp [rip+disp32]" at va must point at the GOT slot got_va (the hooks rely on it) */
static int stub_ok(pid_t pid, uintptr_t base, uint32_t va, uint32_t got_va) {
    uint8_t s[6];
    if (rd(pid, base + va, s, 6) != 0 || s[0] != 0xff || s[1] != 0x25)
        return 0;
    int32_t d;
    memcpy(&d, s + 2, 4);
    return base + va + 6 + (intptr_t)d == base + got_va;
}

static const char *slot_kind(uint64_t v, uintptr_t base) {
    if (v == 0)
        return "EMPTY";
    if (v == base + REG_VA_GOT2_LAZY)
        return "LAZY (eboot+REG_VA_GOT2_LAZY, as on 13.00)";
    if (v >= base && v < base + REG_VA_EBOOT_END)
        return "LAZY at a DIFFERENT eboot address than 13.00's";
    return "RESOLVED (a system-library address)";
}

struct named {
    const char *name;
    const char *lib;
    uintptr_t addr;
};
static struct named g_syms[] = {
    {"sceKernelAllocateDirectMemory", 0, 0},     {"sceKernelAllocateMainDirectMemory", 0, 0},
    {"sceKernelMapDirectMemory", 0, 0},          {"sceKernelGetDirectMemorySize", 0, 0},
    {"sceKernelAvailableDirectMemorySize", 0, 0}, {"mmap", 0, 0},
    {"mprotect", 0, 0},
};
#define NSYMS (sizeof(g_syms) / sizeof(g_syms[0]))
static const char *sym_name(uint64_t a) {
    for (unsigned i = 0; i < NSYMS; i++)
        if (g_syms[i].addr && g_syms[i].addr == a)
            return g_syms[i].name;
    return 0;
}

/* ---- attached mode: the game is already running (run after the frame generation payload) ----
 * Reads the launch hook's record (reg_shared, reg_shared.h REG_VA_SHARED) and watches it: how many times the game
 * registered display buffers, what its last registration was, and where ours went. Read-only like the rest. */
#define VA_REG_DATA REG_VA_SHARED
static void dump_reg(const struct reg_shared *r) {
    out("  registrations seen %lu | last call: handle %#lx set %lu start %lu count %lu attr %#lx\n",
        (unsigned long)r->seen_calls, (unsigned long)r->last[0], (unsigned long)r->last[1], (unsigned long)r->last[2],
        (unsigned long)r->last[3], (unsigned long)r->last[4]);
    out("  combined call: expanded %lu rc %#lx (fallback %lu) -> count %lu, ours from index %lu | game buffers %#lx %#lx\n",
        (unsigned long)r->expanded, (unsigned long)(uint64_t)r->expand_rc, (unsigned long)r->fallback,
        (unsigned long)r->final_count, (unsigned long)r->our_start, (unsigned long)r->game_bufs[0],
        (unsigned long)r->game_bufs[1]);
    for (unsigned i = 0; i < r->nbuf && i < 6; i++)
        out("  our buffer %u: alloc rc %#lx phys %#lx map rc %#lx virt %#lx\n", i, (unsigned long)(uint64_t)r->alloc_rc[i],
            (unsigned long)r->buf_phys[i], (unsigned long)(uint64_t)r->map_rc[i], (unsigned long)r->buf_virt[i]);
    out("  game's buffer records (first 96 bytes):");
    for (int i = 0; i < 12; i++)
        out("%s%#lx", i % 4 ? " " : "\n    ", (unsigned long)r->raw_rec[i]);
    out("\n");
}
static int attached(pid_t pid) {
    const uintptr_t base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
    static struct reg_shared r;
    out("[A] attached to the running game (pid %d, eboot base %#lx)\n", (int)pid, (unsigned long)base);
    if (!base || rd(pid, base + VA_REG_DATA, &r, sizeof(r)) != 0 || r.magic != REG_MAGIC) {
        out("  no launch hook record in this game (magic %#lx): the frame generation payload did not hook this launch.\n"
            "  For the firmware measurements, close the game, run fwprobe, then launch it.\nfwprobe: done\n",
            (unsigned long)r.magic);
        notify("fwprobe: the game is running without the frame generation hook.\nClose it, run fwprobe, then launch.");
        return 1;
    }
    notify("fwprobe (read-only): reading the frame generation hook for 60 s.\nKeep playing.");
    dump_reg(&r);
    uint64_t seen = r.seen_calls, last3 = r.last[3];
    const long t0 = now_ms();
    while (now_ms() - t0 < 60000 && proc_alive(pid)) {
        sleep_ms(50);
        if (rd(pid, base + VA_REG_DATA, &r, sizeof(r)) == 0 && (r.seen_calls != seen || r.last[3] != last3)) {
            out("  +%ld ms: the game registered display buffers again\n", now_ms() - t0);
            dump_reg(&r);
            seen = r.seen_calls;
            last3 = r.last[3];
        }
    }
    out("SUMMARY (attached)\n");
    out("  the game registered display buffers %lu time%s; ours were added to the first (%s, count %lu)\n",
        (unsigned long)seen, seen == 1 ? "" : "s", r.expanded ? "accepted" : "REFUSED", (unsigned long)r.final_count);
    if (seen > 1)
        out("  -> it registered again after launch (last: %lu buffers from index %lu): if that dropped ours, flips to our "
            "indices %lu.. fail with 0x8029000a\n", (unsigned long)r.last[3], (unsigned long)r.last[2],
            (unsigned long)r.our_start);
    out("results: %s (and %s)\nfwprobe: done\n", g_run_path, LOG_PATH);
    notify("fwprobe: done.\nThe game registered display buffers %lu time%s.\nSaved %s", (unsigned long)seen,
           seen == 1 ? "" : "s", g_run_path);
    return 0;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    (void)unlink(LOG_PATH);
    (void)unlink(REGIONS_PATH); /* only written when this run's game check fails: no stale copy from an earlier run */
    {
        const time_t t = time(NULL);
        struct tm tm;
        localtime_r(&t, &tm);
        snprintf(g_run_path, sizeof(g_run_path), "/data/gta6-fwprobe-%04d%02d%02d-%02d%02d%02d.txt",
                 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    }
    out("fwprobe: read-only firmware probe for GTA VI frame generation (writes nothing into the game)\n");
    raise_rights();

    /* 1. firmware */
    const uint32_t fw = kernel_get_fw_version();
    const struct fw_profile *p = fw_profile_for(fw);
    out("[1] firmware: kernel_get_fw_version %#010x (masked %#010x) -> fw_profiles.h row: %s%s\n", fw,
        fw & 0xffff0000u, p ? p->name : "NONE (the payload would refuse this firmware)",
        p && !p->tested ? " (untested)" : "");

    {
        const pid_t running = find_game();
        if (running > 0)
            return attached((pid_t)running);
    }
    out("close GTA VI if it is open, then launch it now (waiting up to %d s)...\n", WAIT_LAUNCH_S);
    notify("fwprobe (read-only) is ready.\nLaunch GTA VI now (within %d minutes).", WAIT_LAUNCH_S / 60);

    /* wait for the launch and for the moment m2inj would arm: RegisterBuffers2's GOT linked */
    pid_t pid = 0;
    uintptr_t base = 0;
    long t_seen = 0, t_arm = 0;
    const long t0 = now_ms();
    while (now_ms() - t0 < WAIT_LAUNCH_S * 1000L) {
        if (!pid) {
            pid = find_game();
            if (pid <= 0) {
                pid = 0;
                sleep_ms(POLL_MS);
                continue;
            }
            t_seen = now_ms();
        }
        if (!proc_alive(pid)) {
            out("the game process ended before it linked\nfwprobe: done\n");
            notify("fwprobe: the game closed before it started. Nothing measured.");
            return 1;
        }
        base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
        uint64_t reg = 0;
        if (base && stub_ok(pid, base, VA_REG_STUB, VA_REG_GOT) && rd(pid, base + VA_REG_GOT, &reg, 8) == 0 && reg &&
            !(reg >= base && reg < base + REG_VA_EBOOT_END)) {
            t_arm = now_ms();
            break;
        }
        sleep_ms(POLL_MS);
    }
    if (!t_arm) {
        out("%s within %d s\nfwprobe: done\n", pid ? "the game never linked RegisterBuffers2" : "no GTA VI launch",
            WAIT_LAUNCH_S);
        notify("fwprobe: %s. Run it again.", pid ? "the game did not finish starting" : "GTA VI was not launched in time");
        return 1;
    }
    out("game pid %d, eboot base %#lx; RegisterBuffers2 linked %ld ms after the process appeared (= m2inj's arm "
        "moment)\n", (int)pid, (unsigned long)base, t_arm - t_seen);

    /* 3a. the second allocator's slot at the arm moment - read first, it is the time-critical one */
    uint64_t v_arm = 0;
    const int rc_arm = rd(pid, base + REG_VA_GOT2, &v_arm, 8);

    /* 2. game check */
    out("[2] game check (the one payload's, before it writes anything):\n");
    const int gc = game_check(pid, base);
    out("  -> %s\n", gc ? "PASS: this is the build the addresses are for" : "FAIL: the payload would stop here");
    notify("fwprobe: game detected, game check %s.\nLoad your save into the world - about %d s left.", gc ? "PASS" : "FAIL", WATCH_S);
    {
        uint8_t st[16];
        uint64_t tgt = 0;
        rd(pid, base + VA_PSSR_STUB, st, 16);
        if (st[0] == 0xff && st[1] == 0x25) {
            int32_t d;
            memcpy(&d, st + 2, 4);
            const uintptr_t slot = base + VA_PSSR_STUB + 6 + (intptr_t)d;
            rd(pid, slot, &tgt, 8);
            out("  PSSR check: an UNPATCHED import stub -> GOT %#lx = %#lx (%s): the game asks the system whether PSSR "
                "is available\n", (unsigned long)slot, (unsigned long)tgt,
                !tgt ? "empty" : (tgt >= base && tgt < base + REG_VA_EBOOT_END) ? "not linked yet" : "a system library");
        } else {
            out("  PSSR check: patched (first bytes %02x %02x %02x %02x), as the 13.00 backport does\n", st[0], st[1],
                st[2], st[3]);
        }
    }
    out("  RegisterBuffers2 stub -> its GOT: %s; SetFlip stub -> its GOT: %s\n",
        stub_ok(pid, base, VA_REG_STUB, VA_REG_GOT) ? "ok" : "MISMATCH",
        stub_ok(pid, base, VA_SF_STUB, VA_SF_GOT) ? "ok" : "MISMATCH");

    /* 4/5. the functions the hooks call, as the game process resolves them */
    const char *const kl[] = {"libkernel.sprx", "libkernel_sys.sprx", "libkernel_web.sprx"};
    out("[4] memory functions in the game process:\n");
    for (unsigned i = 0; i < NSYMS; i++) {
        g_syms[i].addr = lib_sym(pid, kl, 3, g_syms[i].name, &g_syms[i].lib);
        out("  %-36s %#014lx %s\n", g_syms[i].name, (unsigned long)g_syms[i].addr,
            g_syms[i].addr ? g_syms[i].lib : "NOT FOUND");
    }
    const int need_ok = g_syms[0].addr && g_syms[2].addr;
    out("[5] m2inj's required functions (AllocateDirectMemory + MapDirectMemory): %s\n",
        need_ok ? "both resolve" : "MISSING: m2inj would wait forever");
    {
        uint8_t b[8];
        const int mapped = rd(pid, ALLOC2_13_00, b, 8) == 0;
        const char *n = sym_name(ALLOC2_13_00);
        out("  13.00's fallback %#lx on this firmware: %s, %s\n", (unsigned long)ALLOC2_13_00,
            mapped ? "mapped" : "NOT mapped (a call would fault)",
            n ? n : "not any of the functions above");
    }

    /* 3. the slot: at arm, then every change */
    out("[3] second allocator GOT slot %#lx:\n", (unsigned long)(base + REG_VA_GOT2));
    out("  at the arm moment: %#lx  %s%s\n", (unsigned long)v_arm, rc_arm ? "(read failed) " : "",
        slot_kind(v_arm, base));
    uint64_t last = v_arm;
    int changes = 0;
    uint64_t up_last = UINT64_C(-1);
    int up_fallback = 0, up_other = 0;
    long t_up = 0;
    const long tw = now_ms();
    while (now_ms() - tw < WATCH_S * 1000L && proc_alive(pid)) {
        if (now_ms() - t_up >= 1000) { /* [6] the active upscaler, once a second */
            t_up = now_ms();
            uint64_t up = 0, vp = 0;
            if (rd(pid, base + VA_ACTIVE_UPSCALER, &up, 8) == 0) {
                if (up)
                    (void)rd(pid, up, &vp, 8);
                if (up != up_last) {
                    out("  [6] +%ld ms: active upscaler %#lx (%s, vtable %#lx%s)\n", now_ms() - t_arm, (unsigned long)up,
                        !up ? "none yet" : up == base + VA_OBJ_FALLBACK ? "the FALLBACK, as on 13.00" : "NOT the fallback",
                        (unsigned long)vp, vp == base + VA_VT_FALLBACK ? " = the fallback's" : "");
                    up_last = up;
                }
                if (up && up == base + VA_OBJ_FALLBACK)
                    up_fallback++;
                else if (up)
                    up_other++;
            }
        }
        uint64_t v = 0;
        if (rd(pid, base + REG_VA_GOT2, &v, 8) == 0 && v != last) {
            const char *n = sym_name(v);
            out("  +%ld ms after arm: %#lx  %s%s%s\n", now_ms() - t_arm, (unsigned long)v, slot_kind(v, base),
                n ? " = " : "", n ? n : "");
            last = v;
            changes++;
        }
        sleep_ms(POLL_MS);
    }
    if (!proc_alive(pid))
        out("  (the game closed while watching)\n");
    {
        const char *n = sym_name(last);
        out("  after %d s: %#lx  %s%s%s (%d change%s)\n", WATCH_S, (unsigned long)last, slot_kind(last, base),
            n ? " = " : "", n ? n : "", changes, changes == 1 ? "" : "s");
    }

    /* summary in the terms of fw_profiles.h */
    const int lazy_arm = v_arm == 0 || (v_arm >= base && v_arm < base + REG_VA_EBOOT_END);
    out("SUMMARY\n");
    out("  firmware row: %s\n", p ? p->name : "none");
    out("  game check: %s\n", gc ? "PASS" : "FAIL");
    out("  upscaler: %s\n", up_fallback && !up_other ? "the fallback (where frame generation reads motion vectors): OK"
                             : up_other && !up_fallback
                                 ? "NOT the fallback (PSSR?): frame generation's motion vectors and world wait need it"
                             : up_other ? "switched between the fallback and another one"
                                        : "never set during the watch (stay in the game longer next time)");
    if (!lazy_arm)
        out("  slot resolved at arm: m2inj arms hook2 with it directly (no fallback is ever used)\n");
    else if (p && p->alloc2_fallback)
        out("  slot unresolved at arm: this row's fallback %#lx would be armed - %s\n",
            (unsigned long)p->alloc2_fallback,
            sym_name(p->alloc2_fallback) ? "it IS a real function here" : "it is NOT a known function here: WRONG");
    else
        out("  slot unresolved at arm: no fallback; the reghook re-reads it at the game's display registration "
            "(%s by the end of the watch)\n", last && !(last >= base && last < base + REG_VA_EBOOT_END)
                                                    ? "it was resolved"
                                                    : "still unresolved -> hook2 off, late SetFlip path");
    /* a row for fw_profiles.h, for this firmware. The allocator address only goes in as a fallback once two runs
     * saw the same one (it is a system-library address: it must be stable across launches to be worth anything);
     * 0 is always safe. The other three values are 13.00's recipe, copied: only a real session confirms them. */
    {
        const uint32_t m = fw & 0xffff0000u;
        const uint64_t seen = (last && !(last >= base && last < base + REG_VA_EBOOT_END)) ? last : 0;
        uint64_t prev = 0;
        int have_prev = 0;
        const int hf = open(HISTORY_PATH, O_RDONLY);
        if (hf >= 0) {
            char hb[2048];
            const ssize_t n = read(hf, hb, sizeof(hb) - 1);
            close(hf);
            hb[n > 0 ? n : 0] = 0;
            for (char *line = hb; line && *line;) {
                unsigned int f2 = 0;
                unsigned long a2 = 0;
                if (sscanf(line, "%x %lx", &f2, &a2) == 2 && f2 == m) {
                    prev = a2;
                    have_prev = 1;
                }
                line = strchr(line, '\n');
                if (line)
                    line++;
            }
        }
        if (seen) {
            const int wf = open(HISTORY_PATH, O_WRONLY | O_CREAT | O_APPEND, 0777);
            if (wf >= 0) {
                char l[64];
                const int k = snprintf(l, sizeof(l), "%08x %lx\n", m, (unsigned long)seen);
                (void)write(wf, l, (size_t)k);
                close(wf);
            }
        }
        const int stable = seen && have_prev && prev == seen;
        out("ROW for native/m2r/fw_profiles.h (FW_PROFILES[]):\n");
        out("    {%#010xu, \"%x.%02x\", 0, %s%#lx%s, 4, 12, 0}, /* fwprobe: game check %s; allocator slot %s */\n",
            m, m >> 24, (m >> 16) & 0xff, stable ? "UINT64_C(" : "", stable ? (unsigned long)seen : 0UL,
            stable ? ")" : "", gc ? "PASS" : "FAIL",
            !seen ? "never resolved (fallback 0)"
                  : stable ? "resolved to the same address as the last run (fallback set)"
                           : have_prev ? "resolved to a DIFFERENT address than the last run: not stable, fallback 0"
                                       : "resolved; run fwprobe once more to see if the address is stable");
        out("  (4, 12, 0 = 13.00's buffers / memory type / no early region, copied: set tested = 1 only after a full "
            "session works)\n");
    }
    out("results: %s (and %s)\nfwprobe: done\n", g_run_path, LOG_PATH);
    notify("fwprobe: done.\nfirmware %s, game check %s, upscaler %s, allocator slot %s.\nSaved %s",
           p ? p->name : "UNKNOWN", gc ? "PASS" : "FAIL",
           up_fallback && !up_other ? "fallback (OK)" : up_other ? "NOT fallback" : "not seen",
           !lazy_arm ? "linked at start" : (last && !(last >= base && last < base + REG_VA_EBOOT_END)) ? "linked later"
                                                                                                    : "never linked",
           g_run_path);
    return 0;
}
