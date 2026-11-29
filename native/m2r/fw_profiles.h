/* fw_profiles.h - everything in the launch hook that depends on the console's FIRMWARE (not the game build).
 *
 * The game-side addresses (GOT slots, code cave, upscaler vtable, the code fingerprint) belong to the game build
 * (PPSA38500 + its backport) and are the same on every firmware. What differs per firmware is listed here, one row
 * per firmware, picked at startup from kernel_get_fw_version() (ps5-payload-sdk: sdk_ps5_ver, e.g. 0x11600000).
 *
 * To add a firmware: add a row with tested = 0, run it, and set tested = 1 once a full session works. Leave
 * alloc2_fallback at 0 unless you have read the second allocator's resolved address on that firmware from a klog
 * (m2inj prints "second allocator GOT ... = ..."): 0 is always safe (hook2 is skipped while the GOT slot is
 * unresolved and the SetFlip hook takes the memory late instead).
 *
 * The -D build knobs (NBUF, MOD_MEM_TYPE, REGHOOK_ALLOC) still override the row for diagnostic builds.
 * A firmware with no row is refused unless built with -DFW_ALLOW_UNKNOWN=1 (then FW_GENERIC is used).
 */
#pragma once
#include <stdint.h>

struct fw_profile {
    uint32_t fw;              /* kernel_get_fw_version() & 0xffff0000 */
    const char *name;
    int tested;               /* 1 = a full session has worked on this firmware */
    uint64_t alloc2_fallback; /* the second direct-memory allocator's system-library address, used only while its GOT
                               * slot is still lazy at arm time; 0 = none (re-read live at registration) */
    uint32_t nbuf;            /* display buffers appended to the game's 2 (the frame loop needs 4) */
    uint32_t mod_mem_type;    /* direct-memory type for the module region (0xFF = mmap) */
    uint32_t want_mod_region; /* 1 = the reghook pre-allocates the module region + pool at registration */
};

static const struct fw_profile FW_PROFILES[] = {
    /* the author's console: PS5 Pro, 13.00, backport shim - the values the original code had */
    {0x13000000u, "13.00", 1, UINT64_C(0x800299610), 4, 12, 0},
    /* 13.00's library address does not apply, the rest is 13.00's recipe (which its comments say behaves "exactly
     * like 11.40" under the backport shim). fwprobe on a PS5 Pro, 11.60 (2026-11-29, 2 runs): the allocator slot is
     * already resolved when m2inj arms (0x8003146c0 both runs), so no fallback is needed; 0x800299610 is mapped but
     * none of the memory functions. That console's backport leaves the PSSR check (0x8f67550) alone, so the game
     * picks another upscaler (eboot+0xb3d2b70) instead of the fallback the frame generation reads (+0xb3d2db0), and
     * the game check fails. fp_solve on its dumped bytes: the 13.00 backport writes 31 c0 c3 there and every other
     * checked byte is identical. With "PSSR off" (native/patch/pssroff.elf) the same console passes the game
     * check (FP_HASH exactly) and uses the fallback upscaler. In a 40 -> 120 session the game registered its display
     * buffers twice (fixed in reghook.c); frame generation then ran, with flicker and FPS drops still to solve, so
     * tested stays 0. */
    {0x11600000u, "11.60", 0, 0, 4, 12, 0},
    /* PS5 Pro, 13.60, the game NATIVE (no backport, 2026-11-29). The game first-fits ~13.4 of its 13.65 GiB of
     * direct memory, so the one payload shrinks its TileHeap and the reghook stacks buffers, module region and pool
     * at the top at registration (want_mod_region; hook2 is not armed). The game caches its PSSR answer before any
     * patch lands; the game check clears it. A 40 -> 120 LSFG session ran (~113 fps shown, 0 failed submissions). */
    {0x13600000u, "13.60", 1, 0, 4, 12, 1},
};
static const struct fw_profile FW_GENERIC = {0, "unknown", 0, 0, 4, 12, 0};

/* NULL = no row for this firmware (and FW_ALLOW_UNKNOWN is off) */
static inline const struct fw_profile *fw_profile_for(uint32_t raw_fw) {
    const uint32_t fw = raw_fw & 0xffff0000u;
    for (unsigned i = 0; i < sizeof(FW_PROFILES) / sizeof(FW_PROFILES[0]); i++)
        if (FW_PROFILES[i].fw == fw)
            return &FW_PROFILES[i];
#if defined(FW_ALLOW_UNKNOWN) && FW_ALLOW_UNKNOWN
    return &FW_GENERIC;
#else
    return 0;
#endif
}

/* fn_alloc2 for m2inj to arm with, from the GOT slot's value `got_val` read at arm time (eboot at
 * [base, base + eboot_end)). Resolved (outside the eboot) -> it; unresolved -> the firmware's fallback (0 = none,
 * the reghook re-reads the slot at registration). For the 13.00 row this is the original expression exactly:
 * (v2 == 0 || v2 == base + lazy) ? 0x800299610 : v2 - except that any other eboot-internal value also counts as
 * unresolved (the original would have forwarded the game's 6.2 GiB call into its own image). */
static inline uint64_t fw_alloc2_at_arm(const struct fw_profile *p, uint64_t got_val, uint64_t base,
                                        uint64_t eboot_end) {
    const int unresolved = got_val == 0 || (got_val >= base && got_val < base + eboot_end);
    return unresolved ? p->alloc2_fallback : got_val;
}
