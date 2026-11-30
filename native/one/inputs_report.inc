/* inputs_report.inc (included by gta6fg.c) - after the module is in: what the game hands its upscaler each frame
 * (HANDOFF item 55). The module's apply hook publishes the 0xb0-byte inputs at base+0xe7c5500 (mvview.inc, struct
 * mv_pub). This reads them and follows each pointer from OUTSIDE the game - an mdbg read of a bad address just fails,
 * where the game itself would fault - and logs the image descriptors it finds, among them the three images item 44
 * did not name (+0x10, +0x18, +0x20). Read-only; it writes nothing into the game. */
#define VA_PUB MV_VA_PUB
#define PUB_MAGIC 0x3142555056554d47ull /* "GMUVPUB1", as mvview.inc */
struct pub_view {
    uint64_t magic, seq, calls, cuts, upscaler, in[22];
};
_Static_assert(VA_PUB + sizeof(struct pub_view) <= VA_REG_DATA, "the published inputs overlap reg_shared");

static int plausible(uint64_t p) {
    return p >= 0x10000u && (p & 7u) == 0 && p < 0x0000800000000000ull;
}
static uint64_t rd64(pid_t pid, uint64_t a) {
    uint64_t v = 0;
    if (!plausible(a) || rd(pid, (uintptr_t)a, &v, 8) != 0)
        return 0;
    return v;
}
static void log_desc(pid_t pid, const char *how, uint64_t desc) {
    uint64_t q[4];
    if (!plausible(desc) || rd(pid, (uintptr_t)desc, q, sizeof(q)) != 0)
        return;
    const uint32_t d0 = (uint32_t)q[0], d1 = (uint32_t)(q[0] >> 32), d2 = (uint32_t)q[1], d3 = (uint32_t)(q[1] >> 32);
    const uint64_t addr = ((uint64_t)d0 << 8) | ((uint64_t)(d1 & 0xff) << 40);
    const unsigned w = (((d2 & 0x3fffu) << 2) | (d1 >> 30)) + 1u, h = ((d2 >> 14) & 0xffffu) + 1u;
    out("      %s -> desc %#lx: base %#lx %ux%u format %u sw_mode %u type %u dst_sel %#x | %016lx %016lx %016lx %016lx\n",
        how, (unsigned long)desc, (unsigned long)addr, w, h, (d1 >> 20) & 0x1ffu, (d3 >> 20) & 0x1fu, d3 >> 28,
        d3 & 0xfffu, (unsigned long)q[0], (unsigned long)q[1], (unsigned long)q[2], (unsigned long)q[3]);
}
static void report_inputs(pid_t pid, uintptr_t base) {
    struct pub_view pv;
    int ok = 0;
    for (int i = 0; i < 40 && !ok; i++) { /* up to 20 s */
        sleep_ms(500);
        uint64_t s1 = 0;
        if (rd(pid, base + VA_PUB, &pv, sizeof(pv)) != 0 || rd(pid, base + VA_PUB + 8, &s1, 8) != 0)
            continue;
        ok = pv.magic == PUB_MAGIC && (pv.seq & 1u) == 0 && pv.seq == s1 && pv.calls >= 40;
    }
    if (!ok) {
        out("upscaler inputs: not published (the module's apply hook did not run?)\n");
        return;
    }
    out("upscaler inputs at call %lu (camera cuts so far %lu), upscaler %#lx:\n", (unsigned long)pv.calls,
        (unsigned long)pv.cuts, (unsigned long)pv.upscaler);
    for (int i = 0; i < 22; i += 4) {
        char line[160];
        int n = snprintf(line, sizeof(line), "  in[+%#04x]", i * 8);
        for (int j = i; j < i + 4 && j < 22; j++)
            n += snprintf(line + n, sizeof(line) - (size_t)n, " %016lx", (unsigned long)pv.in[j]);
        out("%s\n", line);
    }
    float fl[10];
    memcpy(fl, &pv.in[7], sizeof(fl)); /* +0x38 .. +0x5c */
    const uint8_t *by = (const uint8_t *)&pv.in[7];
    out("  floats +0x38 %g | +0x40 %g +0x44 %g +0x48 %g +0x4c %g | +0x50 %g +0x54 %g +0x58 %g +0x5c %g; bytes +0x3c..+0x3f "
        "%02x %02x %02x %02x (+0x3d = history reset)\n", fl[0], fl[2], fl[3], fl[4], fl[5], fl[6], fl[7], fl[8], fl[9],
        by[4], by[5], by[6], by[7]);
    uint32_t ub[2] = {0, 0};
    if (plausible(pv.upscaler) && rd(pid, (uintptr_t)pv.upscaler + 0xa0, ub, 8) == 0) {
        float uf[2];
        memcpy(uf, ub, 8);
        out("  upscaler +0xa0 (last field of view) %g, +0xa4 (cut threshold) %g\n", uf[0], uf[1]);
    }
    static const int idx[] = {0, 1, 2, 3, 4, 5, 6, 14, 15, 17, 18};
    for (size_t k = 0; k < sizeof(idx) / sizeof(idx[0]); k++) {
        const uint64_t obj = pv.in[idx[k]];
        uint64_t o[8];
        if (!plausible(obj) || rd(pid, (uintptr_t)obj, o, sizeof(o)) != 0)
            continue;
        out("  +%#04x obj %#lx: %016lx %016lx %016lx %016lx %016lx %016lx %016lx %016lx\n", idx[k] * 8,
            (unsigned long)obj, (unsigned long)o[0], (unsigned long)o[1], (unsigned long)o[2], (unsigned long)o[3],
            (unsigned long)o[4], (unsigned long)o[5], (unsigned long)o[6], (unsigned long)o[7]);
        log_desc(pid, "via +8,+0x28,+0x18", rd64(pid, rd64(pid, rd64(pid, obj + 8) + 0x28) + 0x18));
        log_desc(pid, "via +0x28,+0x18", rd64(pid, rd64(pid, obj + 0x28) + 0x18));
    }
}
