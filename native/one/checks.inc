/* checks.inc (included by gta6fg.c) - the safety checks a build for other consoles needs (HANDOFF item 57).
 *  one_verify_game: called by m2inj (M2INJ_VERIFY) the moment the game is linked, BEFORE it writes anything: the
 *    game's code must hash to the build these addresses were made for (fingerprint.h from
 *    native/tools/eboot_fingerprint.py) and the code cave must still be empty. Two code changes are then made,
 *    with the game stopped, only after every check passed (each also accepted as already made):
 *    - PSSR off: the PSSR availability stub returns 0 (the 13.00 backport's change) and the game's cached answer
 *      of it is cleared (on 13.60 the game has already asked by now), so the game uses the fallback upscaler
 *      (mode 6) whose motion vectors and depth the frame generation reads, not PSSR (mode 5);
 *    - TileHeap shrink: every movabs immediate of its size drops by TILEHEAP_SHRINK, so the game leaves room at
 *      the top of direct memory for the frame generation's buffers, module and GPU pool (reg_shared.h).
 *  tester_dll_ok (ONE_TESTER builds, which carry no Lossless.dll): the player's own Lossless.dll must be in
 *    /data/gta6-lsfg and be the version this was built and tested with. */
#include "fingerprint.h"

int one_verify_game(int pid, uintptr_t base);
int one_verify_game(int pid, uintptr_t base) {
    static uint8_t buf[0x1000];
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t r = 0; r < sizeof(FP_REGIONS) / sizeof(FP_REGIONS[0]); r++)
        for (uint32_t off = 0; off < FP_REGIONS[r].len; off += (uint32_t)sizeof(buf)) {
            const uint32_t left = FP_REGIONS[r].len - off;
            const uint32_t n = left < sizeof(buf) ? left : (uint32_t)sizeof(buf);
            if (rd((pid_t)pid, base + FP_REGIONS[r].va + off, buf, n) != 0) {
                out("game check: could not read the game's code at %#x\n", FP_REGIONS[r].va + off);
                return 0;
            }
            for (uint32_t i = 0; i < n; i++)
                h = (h ^ buf[i]) * 0x100000001b3ull;
        }
    int cave_ok = 1, first = -1;
    for (uint32_t off = 0; off < FP_CAVE_LEN && cave_ok; off += (uint32_t)sizeof(buf)) {
        if (rd((pid_t)pid, base + FP_CAVE_VA + off, buf, sizeof(buf)) != 0) {
            cave_ok = 0;
            break;
        }
        if (first < 0)
            first = buf[0];
        for (size_t i = 0; i < sizeof(buf) && cave_ok; i++)
            cave_ok = buf[i] == (uint8_t)first;
    }
    uint64_t pssr = 0;
    const int pssr_read = rd((pid_t)pid, base + FP_PSSR_VA, &pssr, 8) == 0;
    const int pssr_ok = pssr_read && (pssr == FP_PSSR_ORIG_HEAD || pssr == FP_PSSR_OFF_HEAD);
    uint64_t pssr_flag = 0;
    const int flag_ok = rd((pid_t)pid, base + FP_PSSR_FLAG_VA, &pssr_flag, 8) == 0 && (pssr_flag & 0xfe) == 0;
    enum { NTH = sizeof(FP_TILEHEAP_SITES) / sizeof(FP_TILEHEAP_SITES[0]) };
    const uint64_t th_small = (uint64_t)(TILEHEAP_ORIG - TILEHEAP_SHRINK);
    uint64_t th[NTH];
    int th_ok = 1, th_orig = 0;
    for (size_t i = 0; i < NTH; i++) {
        th_ok = th_ok && rd((pid_t)pid, base + FP_TILEHEAP_SITES[i], &th[i], 8) == 0 &&
                (th[i] == (uint64_t)TILEHEAP_ORIG || th[i] == th_small);
        th_orig += th[i] == (uint64_t)TILEHEAP_ORIG;
    }
    const int ok = h == FP_HASH && cave_ok && pssr_ok && flag_ok && th_ok;
    out("game check: code fingerprint %016lx (expected %016lx), code cave %s, PSSR stub %s (answer %s), TileHeap %s"
        " -> %s\n",
        (unsigned long)h, (unsigned long)FP_HASH, cave_ok ? "empty" : "NOT EMPTY",
        !pssr_ok ? "UNKNOWN" : pssr == FP_PSSR_OFF_HEAD ? "off" : "the game's own",
        !flag_ok ? "UNKNOWN" : pssr_flag & 1 ? "PSSR, cached" : "none cached",
        !th_ok ? "UNKNOWN" : th_orig ? "the game's own" : "shrunk",
        ok ? "the build this was made for" : "A DIFFERENT BUILD: not touching it");
    if (!ok)
        return 0;
    uintptr_t at[2 + NTH];
    uint64_t val[2 + NTH];
    size_t n = 0;
    if (pssr == FP_PSSR_ORIG_HEAD) {
        at[n] = base + FP_PSSR_VA;
        val[n++] = FP_PSSR_OFF_HEAD;
    }
    if (pssr_flag & 1) {
        at[n] = base + FP_PSSR_FLAG_VA;
        val[n++] = pssr_flag & ~UINT64_C(0xff);
    }
    for (size_t i = 0; i < NTH; i++)
        if (th[i] != th_small) {
            at[n] = base + FP_TILEHEAP_SITES[i];
            val[n++] = th_small;
        }
    if (n == 0)
        return 1;
    int done = set_ptrs((pid_t)pid, n, at, val) == 0;
    for (size_t k = 0; k < n && done; k++) {
        uint64_t now = 0;
        done = rd((pid_t)pid, at[k], &now, 8) == 0 && now == val[k];
    }
    if (!done) {
        out("game check: could not make the code changes (PSSR off, TileHeap shrink): not touching the game further. "
            "Close it before it gets further.\n");
        return 0;
    }
    out("game check: PSSR off, TileHeap %ld -> %ld MiB (%zu code changes)\n", (long)(TILEHEAP_ORIG >> 20),
        (long)(th_small >> 20), n);
    return 1;
}

#if ONE_TESTER
#define DLL_PATH "/data/gta6-lsfg/Lossless.dll"
#define DLL_SIZE 7521280ull
#define DLL_FNV 0xf472bfac9b8e3813ull /* Lossless Scaling 3.2.2.0's Lossless.dll */
static int tester_dll_ok(void) {
    const int fd = open(DLL_PATH, O_RDONLY);
    if (fd < 0) {
        out("No Lossless.dll in /data/gta6-lsfg. Copy your own (Lossless Scaling 3.2.2.0, from its Steam folder) there "
            "over FTP, then send this again. Nothing done.\n");
        return 0;
    }
    static uint8_t buf[1 << 16];
    uint64_t h = 0xcbf29ce484222325ull, size = 0;
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        size += (uint64_t)n;
        for (ssize_t i = 0; i < n; i++)
            h = (h ^ buf[i]) * 0x100000001b3ull;
    }
    close(fd);
    if (size != DLL_SIZE || h != DLL_FNV) {
        out("This Lossless.dll (%lu bytes, id %016lx) is not the version this build was tested with (Lossless Scaling "
            "3.2.2.0: %lu bytes, id %016lx). Nothing done.\n",
            (unsigned long)size, (unsigned long)h, (unsigned long)DLL_SIZE, (unsigned long)DLL_FNV);
        return 0;
    }
    out("Lossless.dll: Lossless Scaling 3.2.2.0, OK\n");
    return 1;
}
#endif
