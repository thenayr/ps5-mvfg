/* fp_solve.c - which fingerprinted region differs, and the PSSR patch that matches (fwprobe-regions + FP_HASH).
 * From the bytes of every checked region (fwprobe, read on the console) and the expected combined FNV-1a-64, try
 * 16-byte patches of common shapes for region 3 (the PSSR check the 13.00 backport patched) that make it match.
 * Shapes: a k-byte prefix overwrite (rest = the original stub bytes, or 0xcc / 0x90 / 0x00 padding):
 *   xor eax,eax; ret | mov eax,imm32; ret | xor eax,eax; inc eax; ret | mov al,imm8; ret | ret | int3 ...
 * build: gcc -O3 -march=native -o fp_solve fp_solve.c
 * usage: fp_solve gta6-fwprobe-regions.txt f0dbef4206a1328c   (6 hex lines from fwprobe; FP_HASH from fingerprint.h)
 * Assumes regions 1, 2, 4, 5, 6 match the build FP_HASH was made from: a MATCH proves that and gives region 3. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define P 0x100000001b3ull
static uint64_t inv(uint64_t a) { uint64_t x = a; for (int i = 0; i < 6; i++) x *= 2 - a * x; return x; }
static uint8_t R[6][0x1000]; static int L[6];
static uint64_t fwd(uint64_t h, const uint8_t *b, int n) { for (int i = 0; i < n; i++) h = (h ^ b[i]) * P; return h; }
static uint64_t back(uint64_t h, const uint8_t *b, int n, uint64_t pi) { for (int i = n - 1; i >= 0; i--) h = (h * pi) ^ b[i]; return h; }
int main(int argc, char **argv) {
    if (argc != 3) { fprintf(stderr, "usage: fp_solve <gta6-fwprobe-regions.txt> <expected FP_HASH hex>\n"); return 2; }
    FILE *f = fopen(argv[1], "r"); char line[16384];
    if (!f) { perror(argv[1]); return 2; }
    for (int r = 0; r < 6 && fgets(line, sizeof line, f); r++) { int n = 0; for (char *p = line; p[0] && p[1] && p[0] != '\n'; p += 2) { unsigned v; sscanf(p, "%2x", &v); R[r][n++] = (uint8_t)v; } L[r] = n; }
    const uint64_t want = strtoull(argv[2], 0, 16), pi = inv(P);
    uint64_t pre = fwd(fwd(0xcbf29ce484222325ull, R[0], L[0]), R[1], L[1]);   /* state before region 3 */
    uint64_t post = back(back(back(want, R[5], L[5], pi), R[4], L[4], pi), R[3], L[3], pi); /* state after region 3 */
    const uint8_t *orig = R[2]; int found = 0;
    const uint8_t pads[] = {0xcc, 0x90, 0x00};
    /* fill modes: 0 = rest original, 1..3 = rest padding */
    for (int mode = 0; mode < 4; mode++) {
        uint8_t b[16];
        #define TRY(desc) do { if (fwd(pre, b, 16) == post) { printf("MATCH (%s, rest %s):", desc, mode ? (pads[mode-1]==0xcc?"cc":pads[mode-1]==0x90?"90":"00") : "original"); for (int i = 0; i < 16; i++) printf(" %02x", b[i]); printf("\n"); found++; } } while (0)
        #define FILL(k) do { for (int i = (k); i < 16; i++) b[i] = mode ? pads[mode-1] : orig[i]; } while (0)
        FILL(0); b[0] = 0xc3; TRY("ret");
        FILL(3); b[0] = 0x31; b[1] = 0xc0; b[2] = 0xc3; TRY("xor eax,eax; ret");
        FILL(3); b[0] = 0x33; b[1] = 0xc0; b[2] = 0xc3; TRY("xor eax,eax; ret (33 c0)");
        FILL(4); b[0] = 0x48; b[1] = 0x31; b[2] = 0xc0; b[3] = 0xc3; TRY("xor rax,rax; ret");
        FILL(5); b[0] = 0x31; b[1] = 0xc0; b[2] = 0xff; b[3] = 0xc0; b[4] = 0xc3; TRY("xor eax,eax; inc eax; ret");
        for (int v = 0; v < 256; v++) { FILL(3); b[0] = 0xb0; b[1] = (uint8_t)v; b[2] = 0xc3; TRY("mov al,imm8; ret"); }
        for (uint64_t v = 0; v < (1ull << 32); v++) {
            b[0] = 0xb8; memcpy(b + 1, &v, 4); b[5] = 0xc3; FILL(6);
            if (fwd(pre, b, 16) == post) TRY("mov eax,imm32; ret");
            b[0] = 0x48; b[1] = 0xc7; b[2] = 0xc0; memcpy(b + 3, &v, 4); b[7] = 0xc3; FILL(8);
            if (fwd(pre, b, 16) == post) TRY("mov rax,simm32; ret");
        }
    }
    printf(found ? "%d match(es)\n" : "no match among the shapes tried\n", found);
    return !found;
}
