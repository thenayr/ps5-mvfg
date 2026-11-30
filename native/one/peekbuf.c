/* peekbuf.c - read-only diagnostic: what is in the game's display buffers (pixel layout, HDR or not).
 * Send while GTA VI is running with frame generation loaded. It reads (mdbg) the two game buffers and our first one
 * from the addresses in the launch hook's reg_shared and writes /data/gta6-peek.bin:
 *   for each of the three buffers: 1 MiB from its start, 1 MiB from its middle (6 MiB in all),
 * and prints the top-byte statistics the module's HDR detection uses. Nothing in the game is written. */
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/sysctl.h>
#include <sys/user.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>
#include <ps5/mdbg.h>

#include "reg_shared.h"

#define TITLE_ID "PPSA38500"
#define AUTHID_DEBUGGER UINT64_C(0x4800000000010003)
#define VA_REG_DATA REG_VA_SHARED
#define BUF_BYTES 33423360ULL
#define CHUNK (1u << 20)

typedef struct app_info {
    uint32_t app_id;
    uint64_t unknown1;
    uint32_t app_type;
    char title_id[10];
    char unknown2[0x3c];
} app_info_t;
int sceKernelGetAppInfo(pid_t pid, app_info_t *info);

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

int main(void) {
    static const uint8_t caps[16] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                     0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    const pid_t self = getpid();
    if (kernel_get_ucred_authid(self) != AUTHID_DEBUGGER) {
        (void)kernel_set_ucred_authid(self, AUTHID_DEBUGGER);
        (void)kernel_set_ucred_caps(self, caps);
    }
    const pid_t pid = find_game();
    if (pid <= 0) {
        printf("peekbuf: GTA VI is not running\n");
        return 1;
    }
    const uintptr_t base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
    static struct reg_shared rs;
    if (!base || mdbg_copyout(pid, (intptr_t)(base + VA_REG_DATA), &rs, sizeof(rs)) != 0 || rs.magic != REG_MAGIC) {
        printf("peekbuf: no launch hook data in pid %d (the payload must have hooked this launch)\n", (int)pid);
        return 1;
    }
    const uint64_t bufs[3] = {rs.game_bufs[0], rs.game_bufs[1], rs.buf_virt[0]};
    static uint8_t chunk[CHUNK];
    (void)unlink("/data/gta6-peek.bin");
    const int fd = open("/data/gta6-peek.bin", O_WRONLY | O_CREAT | O_TRUNC, 0777);
    for (int b = 0; b < 3; b++)
        for (int part = 0; part < 2; part++) {
            const uint64_t off = part ? ((BUF_BYTES / 2) & ~(uint64_t)0xffff) : 0;
            memset(chunk, 0, sizeof(chunk));
            const int rc = mdbg_copyout(pid, (intptr_t)(bufs[b] + off), chunk, sizeof(chunk));
            uint32_t ge_c0 = 0, ff = 0, zero = 0, n = 0;
            for (size_t i = 3; i < sizeof(chunk); i += 4 * 61, n++) {
                ge_c0 += chunk[i] >= 0xc0;
                ff += chunk[i] == 0xff;
                zero += chunk[i] == 0;
            }
            printf("peekbuf: %s buffer %d at %#lx +%#lx: read rc %d; top byte of %u pixels: >=0xc0 %u, ==0xff %u, ==0 %u; "
                   "first pixels %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x\n",
                   b < 2 ? "game" : "our", b < 2 ? b : 0, (unsigned long)bufs[b], (unsigned long)off, rc, n, ge_c0, ff,
                   zero, chunk[0], chunk[1], chunk[2], chunk[3], chunk[4], chunk[5], chunk[6], chunk[7], chunk[8],
                   chunk[9], chunk[10], chunk[11], chunk[12], chunk[13], chunk[14], chunk[15]);
            if (fd >= 0)
                (void)write(fd, chunk, sizeof(chunk));
        }
    if (fd >= 0)
        close(fd);
    printf("peekbuf: wrote /data/gta6-peek.bin (6 MiB). Nothing in the game was changed.\n");
    return 0;
}
