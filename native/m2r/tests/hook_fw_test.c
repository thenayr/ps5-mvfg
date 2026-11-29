/* hook_fw_test.c - host test for the firmware profiles and the reghook (run_hook_fw_test.sh builds it).
 *
 * The reghook runs inside the game, so this drives it with a fake game: fake libkernel functions, a fake
 * RegisterBuffers2 and a real 8-byte "GOT slot". It is built twice from reghook.c - the original from git (old_*)
 * and the working tree's (new_*) - with sp() pointed at g_shared instead of the patched movabs immediate.
 *
 * Checks:
 *   1. fw_profile_for: the rows, the version mask, unknown firmware refused.
 *   2. fw_alloc2_at_arm with the 13.00 row == the original m2inj expression for every value the original handled.
 *   3. 13.00 scenarios: old and new reghook leave the same shared struct and make the same calls, byte for byte.
 *   4. 11.60 scenarios: the 13.00 library address is never called; hook2 is installed only from a resolved slot.
 *   5. hook2's log stays inside reg_shared's page (the old one overruns into alloc_shared after 53 entries).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "../reg_shared.h"
#include "../fw_profiles.h"

/* both reghook builds read their struct from here (the test's sp()) */
unsigned char g_page[3 * REG_SHARED_PAGE] __attribute__((aligned(4096)));
struct reg_shared *g_shared = (struct reg_shared *)(void *)g_page;

uint64_t old_reg_entry(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
uint64_t new_reg_entry(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
uint64_t old_hook2(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
uint64_t new_hook2(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

static int fails;
#define CHECK(c, ...)                                                                                                  \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fails++;                                                                                                   \
            printf("  FAIL %s:%d: ", __FILE__, __LINE__);                                                              \
            printf(__VA_ARGS__);                                                                                       \
            printf("\n");                                                                                              \
        }                                                                                                              \
    } while (0)

/* ---- the fake game ---- */
static char g_log[8192];
static size_t g_loglen;
static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...) {
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    g_loglen += (size_t)vsnprintf(g_log + g_loglen, sizeof(g_log) - g_loglen, fmt, ap);
    __builtin_va_end(ap);
}
static int64_t g_next_phys;
static uint64_t g_next_virt;
static int32_t f_alloc(int64_t a, int64_t b, uint64_t len, uint64_t al, int32_t type, int64_t *phys) {
    logf_("alloc %lx %lx %lx %lx %d\n", (long)a, (long)b, (unsigned long)len, (unsigned long)al, type);
    *phys = g_next_phys;
    g_next_phys += (int64_t)len;
    return 0;
}
static int32_t f_map(void **v, uint64_t len, int32_t prot, int32_t fl, int64_t phys, uint64_t al) {
    logf_("map %lx %d %d %lx %lx\n", (unsigned long)len, prot, fl, (long)phys, (unsigned long)al);
    *v = (void *)(uintptr_t)g_next_virt;
    g_next_virt += len;
    return 0;
}
static int64_t f_dms(void) { return INT64_C(0x380000000); }
static int32_t f_avail(int64_t a, int64_t b, uint64_t al, int64_t *ph, uint64_t *sz) {
    /* the kernel's order: sceKernelAvailableDirectMemorySize(start, end, align, &phys, &size) */
    (void)a, (void)b, (void)al;
    *ph = 0x200000000;
    *sz = 0x40000000;
    return 0;
}
static int f_mprotect(void *p, uint64_t n, int prot) {
    logf_("mprotect %lx %d\n", (unsigned long)n, prot);
    (void)p;
    return 0;
}
static int32_t f_register(int32_t h, int32_t set, int32_t start, void *bufs, int32_t count, void *attr, int32_t a7,
                          void *a8) {
    const uint64_t *b = bufs;
    logf_("register h%d set%d start%d count%d attr%p a7 %d a8 %p first %lx last %lx\n", h, set, start, count, attr, a7,
          a8, (unsigned long)b[0], (unsigned long)b[4 * (count - 1)]);
    return 0;
}
/* the second allocator as the game's libkernel resolves it (any real function: hook2 forwards to it) */
static int32_t f_alloc2(int64_t a, int64_t b, uint64_t len, uint64_t al, int32_t type, int64_t *phys) {
    logf_("ALLOC2 ");
    return f_alloc(a, b, len, al, type, phys);
}

/* the game's GOT slot for the second allocator: a real word; the "eboot" is the address range around it */
/* in its own mapping, far from this binary's code: the reghook treats [slot - REG_VA_GOT2, + REG_VA_EBOOT_END) as
 * the eboot, and the stand-in library function (f_alloc2) must lie outside it, as libkernel does on the console */
static uint64_t *g_got2_p;
#define g_got2 (*g_got2_p)
static uint64_t eboot_base(void) { return (uint64_t)(uintptr_t)g_got2_p - REG_VA_GOT2; }
static uint64_t lazy_value(void) { return eboot_base() + REG_VA_GOT2_LAZY; }
#define HOOK2_ADDR UINT64_C(0x12345000) /* stands for cave + 0xC00 in the game: compared, never called */

static uint64_t g_bufs[2][4] = {{0x1000000, 1, 2, 3}, {0x3000000, 1, 2, 3}};
static uint64_t g_attr[8];

/* arm the shared struct the way m2inj does */
static void arm(uint64_t fn_alloc2, uint64_t got_val, uint32_t mod_mem_type) {
    memset(g_page, 0, sizeof(g_page));
    memset(g_page + REG_SHARED_PAGE, 0xa5, sizeof(g_page) - REG_SHARED_PAGE); /* alloc_shared stand-in: canary */
    g_loglen = 0;
    g_log[0] = 0;
    g_next_phys = 0x100000000;
    g_next_virt = 0x9000000000;
    g_got2 = got_val;
    struct reg_shared *s = g_shared;
    s->magic = REG_MAGIC;
    s->orig_register = (uint64_t)(uintptr_t)f_register;
    s->fn_alloc = (uint64_t)(uintptr_t)f_alloc;
    s->fn_map = (uint64_t)(uintptr_t)f_map;
    s->fn_dms = (uint64_t)(uintptr_t)f_dms;
    s->fn_avail = (uint64_t)(uintptr_t)f_avail;
    s->fn_mprotect = (uint64_t)(uintptr_t)f_mprotect;
    s->fn_alloc2 = fn_alloc2;
    s->got2 = (uint64_t)(uintptr_t)g_got2_p;
    s->hook2_addr = HOOK2_ADDR;
    s->want_expand = 1;
    s->nbuf = 4;
    s->buf_bytes = 33423360ULL;
    s->mod_mem_type = mod_mem_type;
    s->buf_mem_type = 12;                 /* m2inj: BUF_MEM_TYPE */
    s->pool_mem_type = 12;                /* m2inj: MOD_POOL_TYPE */
    s->tileheap_bytes = 0x185c00000;      /* m2inj: the live TileHeap immediate, unshrunk on the backports */
}

typedef uint64_t (*entry_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef uint64_t (*hook2_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

/* the game's startup: register its 2 buffers, then (through the hooked GOT) its allocations incl. the 6.2 GiB one */
static void run_game(entry_t entry, hook2_t hook2, int n_allocs) {
    entry(1, 0, 0, (uint64_t)(uintptr_t)g_bufs, 2, (uint64_t)(uintptr_t)g_attr, 0, 0);
    if (g_got2 != HOOK2_ADDR)
        return; /* the game's allocations go straight to the system: hook2 never runs */
    int64_t phys;
    for (int i = 0; i < n_allocs; i++)
        hook2(0, 0x380000000, i == 3 ? 0x185c00000 : 0xd00000, 0x200000, i == 3 ? 1 : 11,
              (uint64_t)(uintptr_t)&phys);
}

struct snap {
    unsigned char page[sizeof(g_page)];
    char log[sizeof(g_log)];
    uint64_t got2;
};
static void take(struct snap *x) {
    /* the counters/fields the new hook adds (the original has no such fields): not part of the comparison */
    g_shared->expand_count = 0;
    g_shared->expand_first_rc = 0;
    g_shared->first_handle = g_shared->first_set = g_shared->first_start = 0;
    memset(g_shared->attr0, 0, sizeof(g_shared->attr0));
    memset(g_shared->attr1, 0, sizeof(g_shared->attr1));
    g_shared->first_attr_seen = 0;
    g_shared->top_use = 0; /* the old hook sizes the (unused) early block here; the new defers to hook2 */
    /* the h2[] diagnostic ring is bounded by the struct page, so the new hook logs fewer entries than
     * the old when the page fills; check 6 validates the ring and the canary on its own */
    g_shared->h2_n = g_shared->h2_seq = g_shared->h2_total = 0;
    memset(g_shared->h2, 0, sizeof(g_shared->h2));
    memcpy(x->page, g_page, sizeof(g_page));
    memcpy(x->log, g_log, sizeof(g_log));
    x->got2 = g_got2;
}

/* 13.00: old and new must do the same thing. n_allocs <= 52 so neither log runs past the page. */
static void same_as_old(const char *name, uint64_t fn_alloc2, uint64_t got_val, int n_allocs) {
    static struct snap a, b;
    arm(fn_alloc2, got_val, 12);
    run_game(old_reg_entry, old_hook2, n_allocs);
    take(&a);
    arm(fn_alloc2, got_val, 12);
    run_game(new_reg_entry, new_hook2, n_allocs);
    take(&b);
    const int same = memcmp(&a, &b, sizeof(a)) == 0;
    if (!same) {
        const unsigned char *pa = (const unsigned char *)&a, *pb = (const unsigned char *)&b;
        for (size_t i = 0; i < sizeof(a); i++)
            if (pa[i] != pb[i]) {
                const char *what = i < sizeof(a.page) ? "page" : (i < sizeof(a.page) + sizeof(a.log) ? "log" : "got2");
                printf("  first diff at snap+%zu (%s): %02x vs %02x\n", i, what, pa[i], pb[i]);
                break;
            }
    }
    printf("  13.00 %-44s %s\n", name, same ? "identical to the original" : "DIFFERENT");
    CHECK(same, "%s: old/new differ\n--- old:\n%s--- new:\n%s", name, a.log, b.log);
}

int main(void) {
    void *m = mmap((void *)(uintptr_t)UINT64_C(0x600000000000), 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED)
        return 2;
    g_got2_p = m;
    {
        const uint64_t code = (uint64_t)(uintptr_t)f_alloc2, eb = eboot_base();
        if (code >= eb && code < eb + REG_VA_EBOOT_END) {
            printf("test setup: the fake GOT landed next to the code (%p); cannot run\n", m);
            return 2;
        }
    }
    printf("1. firmware profiles\n");
    CHECK(fw_profile_for(0x13000000u) == &FW_PROFILES[0], "13.00 row");
    CHECK(fw_profile_for(0x13000012u) == &FW_PROFILES[0], "13.00 with a low-word revision");
    CHECK(fw_profile_for(0x11600000u) == &FW_PROFILES[1], "11.60 row");
    CHECK(fw_profile_for(0x11600005u) == &FW_PROFILES[1], "11.60 with a low-word revision");
    CHECK(fw_profile_for(0x12000000u) == 0, "12.00 must be refused (no row)");
    CHECK(fw_profile_for(0x13600000u) == &FW_PROFILES[2] && FW_PROFILES[2].want_mod_region == 1 &&
              FW_PROFILES[2].alloc2_fallback == 0,
          "13.60 row: early placement, no library-address fallback");
    CHECK(fw_profile_for(0) == 0, "0 (version unreadable) must be refused");
    CHECK(FW_PROFILES[0].alloc2_fallback == UINT64_C(0x800299610) && FW_PROFILES[0].nbuf == 4 &&
              FW_PROFILES[0].mod_mem_type == 12 && FW_PROFILES[0].want_mod_region == 0,
          "13.00 row must hold the original constants (0x800299610, NBUF 4, type 12, no early region)");
    printf("  done\n");

    printf("2. arm-time fn_alloc2 (m2inj)\n");
    {
        const uint64_t base = 0x400000, end = REG_VA_EBOOT_END, lazy = base + REG_VA_GOT2_LAZY;
        const uint64_t vals[] = {0, lazy, UINT64_C(0x800299610), UINT64_C(0x801234560), base + end};
        const struct fw_profile *p13 = &FW_PROFILES[0], *p116 = &FW_PROFILES[1];
        for (unsigned i = 0; i < sizeof(vals) / sizeof(vals[0]); i++) {
            const uint64_t v2 = vals[i];
            const uint64_t orig = (v2 == 0 || v2 == lazy) ? UINT64_C(0x800299610) : v2; /* m2inj.c at git HEAD */
            CHECK(fw_alloc2_at_arm(p13, v2, base, end) == orig, "13.00 v2 %#lx: %#lx vs original %#lx",
                  (unsigned long)v2, (unsigned long)fw_alloc2_at_arm(p13, v2, base, end), (unsigned long)orig);
        }
        CHECK(fw_alloc2_at_arm(p116, 0, base, end) == 0, "11.60 empty slot -> 0");
        CHECK(fw_alloc2_at_arm(p116, lazy, base, end) == 0, "11.60 lazy slot -> 0 (never 0x800299610)");
        CHECK(fw_alloc2_at_arm(p116, 0x801234560, base, end) == 0x801234560, "11.60 resolved slot -> it");
        CHECK(fw_alloc2_at_arm(p13, base + 0x1234, base, end) == UINT64_C(0x800299610),
              "13.00 other in-eboot value -> fallback (the one intended difference)");
        printf("  done\n");
    }

    const uint64_t lib13 = (uint64_t)(uintptr_t)f_alloc2; /* stands for 0x800299610: something callable */

    printf("3. 13.00: the new reghook against the original\n");
    same_as_old("slot resolved at arm time", lib13, lib13, 10);
    same_as_old("slot lazy at arm, fallback address armed", lib13, lazy_value(), 10);
    same_as_old("no second allocator (fn_alloc2 = 0, slot empty)", 0, 0, 10);
    same_as_old("52 allocations (the last entry inside the page)", lib13, lib13, 52);

    printf("4. 11.60\n");
    {
        /* lazy at arm and still lazy at registration: no hook2, the GOT is not touched */
        arm(fw_alloc2_at_arm(&FW_PROFILES[1], lazy_value(), eboot_base(), REG_VA_EBOOT_END), lazy_value(), 12);
        run_game(new_reg_entry, new_hook2, 10);
        CHECK(g_shared->fn_alloc2 == 0 && !g_shared->h2_installed && g_got2 == lazy_value(),
              "still lazy: hook2 must stay off and the slot untouched (fn_alloc2 %#lx installed %lu)",
              (unsigned long)g_shared->fn_alloc2, (unsigned long)g_shared->h2_installed);
        CHECK(g_shared->expanded == 1 && g_shared->final_count == 6, "the buffers must still register (2 + 4)");
        CHECK(!strstr(g_log, "ALLOC2"), "nothing may be forwarded anywhere");
        printf("  lazy at arm and at registration: hook2 off, slot untouched, 6 buffers registered\n");

        /* lazy at arm, resolved by the time the game registers: hook2 forwards to the live address */
        arm(0, lazy_value(), 12);
        g_got2 = lib13;
        run_game(new_reg_entry, new_hook2, 10);
        CHECK(g_shared->fn_alloc2 == lib13 && g_shared->h2_installed && g_got2 == HOOK2_ADDR,
              "resolved at registration: hook2 must forward to the live address");
        CHECK(g_shared->late_done && g_shared->mod_region && g_shared->pool_base,
              "the 6.2 GiB call must trigger the late module region + pool");
        CHECK(strstr(g_log, "ALLOC2") != 0, "the game's allocations must reach the real allocator");
        printf("  lazy at arm, resolved at registration: hook2 on, forwards to the live address\n");

        /* the slot pointing into the game's own image is never trusted */
        arm(0, eboot_base() + 0x1000, 12);
        run_game(new_reg_entry, new_hook2, 10);
        CHECK(!g_shared->h2_installed, "an in-eboot slot value must not be used");
        printf("  in-eboot slot value: ignored\n");
    }

    printf("5. the game registers its display buffers twice (measured on 11.60)\n");
    {
        /* launch registration, then the game's second one (same handle, set 0, start 0, count 2) */
        arm(lib13, lib13, 12);
        new_reg_entry(1, 0, 0, (uint64_t)(uintptr_t)g_bufs, 2, (uint64_t)(uintptr_t)g_attr, 0, 0);
        new_reg_entry(1, 0, 0, (uint64_t)(uintptr_t)g_bufs, 2, (uint64_t)(uintptr_t)g_attr, 0, 0);
        const int two6 = strstr(g_log, "count6") && strstr(strstr(g_log, "count6") + 1, "count6");
        CHECK(two6 && !strstr(g_log, "count2"), "both registrations must include ours (count 6):\n%s", g_log);
        CHECK(g_shared->expanded == 1 && g_shared->expand_count == 2 && g_shared->our_start == 2 &&
                  g_shared->final_count == 6,
              "after the second: expanded %lu count %lu start %lu final %lu", (unsigned long)g_shared->expanded,
              (unsigned long)g_shared->expand_count, (unsigned long)g_shared->our_start,
              (unsigned long)g_shared->final_count);
        int allocs = 0; /* log lines that start with "alloc " (fake sceKernelAllocateDirectMemory calls) */
        for (const char *q = g_log; *q; q = strchr(q, '\n') ? strchr(q, '\n') + 1 : q + strlen(q))
            allocs += !strncmp(q, "alloc ", 6);
        CHECK(allocs == 4, "our 4 buffers must be allocated once, not again (%d allocations)", allocs);
        printf("  new: both registrations carry ours (count 6), buffers allocated once, ours stay at index 2\n");
        arm(lib13, lib13, 12);
        old_reg_entry(1, 0, 0, (uint64_t)(uintptr_t)g_bufs, 2, (uint64_t)(uintptr_t)g_attr, 0, 0);
        old_reg_entry(1, 0, 0, (uint64_t)(uintptr_t)g_bufs, 2, (uint64_t)(uintptr_t)g_attr, 0, 0);
        printf("  original: second registration %s\n", strstr(g_log, "count2") ? "has the game's 2 only (ours dropped)"
                                                                                : "still has ours");
        CHECK(strstr(g_log, "count2") != 0, "the original is expected to drop ours on the second registration");
    }

    printf("6. hook2's log stays in its page\n");
    {
        static unsigned char canary[sizeof(g_page) - REG_SHARED_PAGE];
        memset(canary, 0xa5, sizeof(canary));
        arm(lib13, lib13, 12);
        run_game(old_reg_entry, old_hook2, 70);
        const int old_over = memcmp(g_page + REG_SHARED_PAGE, canary, sizeof(canary)) != 0;
        arm(lib13, lib13, 12);
        run_game(new_reg_entry, new_hook2, 70);
        const int new_over = memcmp(g_page + REG_SHARED_PAGE, canary, sizeof(canary)) != 0;
        printf("  70 allocations: original %s alloc_shared, new %s (h2_n %lu, h2_seq %lu)\n",
               old_over ? "OVERWRITES" : "keeps", new_over ? "OVERWRITES it" : "keeps it",
               (unsigned long)g_shared->h2_n, (unsigned long)g_shared->h2_seq);
        CHECK(!new_over, "the new hook2 must not write past reg_shared's page");
        CHECK(g_shared->h2_seq == 70, "every call must still be counted");
    }

    printf(fails ? "\nFAILED: %d check(s)\n" : "\nall checks passed\n", fails);
    return fails != 0;
}
