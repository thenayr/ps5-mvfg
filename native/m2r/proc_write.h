/* proc_write.h - writes into another process, one 4 KiB page at a time.
 * kernel_proc_copyin writes past the end when [addr, addr + n) crosses a 4 KiB page: the part in the second page gets
 * n bytes, not the n that are left (measured on a PS5 Pro, 13.60, in the game's code padding: 21 bytes at ...ff0 also
 * wrote the 16 bytes after them, from the source buffer's own tail). A reghook blob or a shared struct written across
 * a page boundary so put the payload's unrelated memory into the bytes after it - another mod's code and data there
 * (VI-Patch) were overwritten and the game crashed while loading. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef int (*proc_copyin_fn)(pid_t pid, const void *buf, intptr_t addr, size_t len);

static inline int proc_copyin_paged(proc_copyin_fn fn, pid_t pid, const void *src, uintptr_t addr, size_t n) {
    const uint8_t *s = (const uint8_t *)src;
    while (n) {
        size_t k = 0x1000u - (addr & 0xfffu);
        if (k > n)
            k = n;
        if (fn(pid, s, (intptr_t)addr, k) != 0)
            return -1;
        s += k;
        addr += k;
        n -= k;
    }
    return 0;
}
