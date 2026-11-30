/* m3b2c.c - M3b-2c: load a real SCE module (with imports) into GTA VI and resolve its imports (2026-11-27).
 *
 * Generalizes m3b2b to a real PS5 module shape: no section headers, so everything is found through PT_DYNAMIC.
 * Loads an embedded module (testmod_blob.h = the raw SCE ELF from build-testmod.sh: module_start entry + 3 imports
 * open/write/close):
 *   1. parse program headers: PT_LOAD segments (map them) + PT_DYNAMIC (DT_STRTAB/DT_SYMTAB/DT_RELA/DT_NEEDED/
 *      DT_SCE_NEEDED_MODULE);
 *   2. thread mmaps one region sized for the whole module;
 *   3. copy each PT_LOAD segment, zero bss;
 *   4. apply R_X86_64_RELATIVE relocations (write base + addend at base + offset);
 *   5. resolve imports: for each R_X86_64_GLOB_DAT / R_X86_64_JUMP_SLOT relocation, read the mangled symbol name
 *      "NID#LIBID#MODULEID", look up the module's soname (DT_NEEDED, ordered by module id), get its handle
 *      (kernel_dynlib_handle), resolve the NID (kernel_dynlib_resolve), and write the address into the GOT;
 *   6. mprotect each PT_LOAD segment per its flags (text RX, rodata R, data RW);
 *   7. call base + e_entry = module_start(s); it writes /data/gta6-mod-ran.txt through the resolved open/write/close.
 *
 * Success = the marker file appears (module_start ran and its imports resolved) + the call returned.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/user.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>
#include <ps5/mdbg.h>

#include "threadblob_blob.h"
#include "alloc_shared.h"
#include "reg_shared.h" /* the reghook's struct: read mod_region (the pre-allocated module region) */
#include "proc_write.h"

/* the embedded ps5vk module (mod-native.elf) as a raw binary object (ld -r -b binary) */
extern const unsigned char _binary_vk_bin_start[];
extern const unsigned char _binary_vk_bin_end[];
#define testmod _binary_vk_bin_start
#define testmod_len ((unsigned int)(_binary_vk_bin_end - _binary_vk_bin_start))
#ifndef M3B3C_EMBED_DLL
#define M3B3C_EMBED_DLL 1 /* 0 (native/one tester builds): no Lossless.dll inside; the player's own copy must be in /data/gta6-lsfg */
#endif
#if M3B3C_EMBED_DLL
extern const unsigned char _binary_lossless_bin_start[];
extern const unsigned char _binary_lossless_bin_end[];
#endif

#define TITLE_ID "PPSA38500"
#define AUTHID_DEBUGGER UINT64_C(0x4800000000010003)
#define VA_SF_STUB 0x8f69210u
#define VA_SF_GOT 0xa3eb6c0u
#define VA_CAVE TB_VA             /* the threadblob: its SetFlip hook here, its thread part at + TB_THREAD_OFF */
#define VA_DATA ALLOC_VA_SHARED
#define VA_REG_DATA REG_VA_SHARED /* the reghook's reg_shared (m2r), for the pre-allocated module region */
#define VA_EBOOT_END 0xe7c8000u
#define THREAD_ENTRY_OFF TB_THREAD_OFF
#define MARKER_PATH "/data/gta6-lsfg-ok.txt"
#define RUN_ENTRY 1 /* 0 = dry run: load + relocate + resolve imports, but do NOT call module_start */
/* M3e in-process load (default 1): build the fully-relocated image in the payload's OWN memory, write
 * it to a file, and let the in-game thread read() it into its region - instead of writing the region
 * from outside (kernel_proc_copyin), which wedges the console on 13.00's region at 0x208100000.
 * G6_INPROC_LOAD=0 restores the external-write path (with the load-address guard) for 11.40. */
#ifndef G6_INPROC_LOAD
#define G6_INPROC_LOAD 1
#endif
#define IMAGE_PATH "/data/gta6-lsfg/module.img"

/* --- ELF64 (little-endian x86_64) --- */
typedef uint64_t Elf64_Addr, Elf64_Off, Elf64_Xword;
typedef uint16_t Elf64_Half;
typedef uint32_t Elf64_Word;
typedef int64_t Elf64_Sxword;

typedef struct {
    unsigned char e_ident[16];
    Elf64_Half e_type;
    Elf64_Half e_machine;
    Elf64_Word e_version;
    Elf64_Addr e_entry;
    Elf64_Off e_phoff;
    Elf64_Off e_shoff;
    Elf64_Word e_flags;
    Elf64_Half e_ehsize;
    Elf64_Half e_phentsize;
    Elf64_Half e_phnum;
    Elf64_Half e_shentsize;
    Elf64_Half e_shnum;
    Elf64_Half e_shstrndx;
} Elf64_Ehdr;

typedef struct {
    Elf64_Word p_type;
    Elf64_Word p_flags;
    Elf64_Off p_offset;
    Elf64_Addr p_vaddr;
    Elf64_Addr p_paddr;
    Elf64_Xword p_filesz;
    Elf64_Xword p_memsz;
    Elf64_Xword p_align;
} Elf64_Phdr;

typedef struct {
    Elf64_Sxword d_tag;
    union {
        Elf64_Xword d_val;
        Elf64_Addr d_ptr;
    } d_un;
} Elf64_Dyn;

typedef struct {
    Elf64_Word st_name;
    unsigned char st_info;
    unsigned char st_other;
    Elf64_Half st_shndx;
    Elf64_Addr st_value;
    Elf64_Xword st_size;
} Elf64_Sym;

typedef struct {
    Elf64_Addr r_offset;
    Elf64_Xword r_info;
    Elf64_Sxword r_addend;
} Elf64_Rela;

#define EM_X86_64 62
#define PT_LOAD 1
#define PT_DYNAMIC 2
#define PF_X 1
#define PF_W 2
#define PF_R 4

#define DT_NULL 0
#define DT_NEEDED 1
#define DT_STRTAB 5
#define DT_SYMTAB 6
#define DT_RELA 7
#define DT_RELASZ 8
#define DT_INIT_ARRAY 25
#define DT_INIT_ARRAYSZ 27
#define DT_STRSZ 10
#define DT_SYMENT 11
#define DT_JMPREL 23
#define DT_SCE_NEEDED_MODULE 0x61000045

#define ELF64_R_TYPE(i) ((uint32_t)((i) & 0xffffffff))
#define ELF64_R_SYM(i) ((uint32_t)((i) >> 32))
#define R_X86_64_64 1
#define R_X86_64_GLOB_DAT 6
#define R_X86_64_JUMP_SLOT 7
#define R_X86_64_RELATIVE 8

#define MAX_NEEDED 8

static uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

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
    klog_printf("m3b2c: %s", line);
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
    if (sysctl(mib, 4, buf, &len, NULL, 0) != 0 || len == 0)
        return -1;
    return ((struct kinfo_proc *)buf)->ki_pid == pid ? (((struct kinfo_proc *)buf)->ki_stat == 4) : -1;
}
static int rd(pid_t pid, uintptr_t addr, void *dst, size_t n) {
    memset(dst, 0, n);
    return mdbg_copyout(pid, (intptr_t)addr, dst, n);
}
static int wr(pid_t pid, uintptr_t addr, const void *src, size_t n, const char *what) {
    uint8_t *back = malloc(n);
    if (!back)
        return -1;
    int ok = (proc_copyin_paged(kernel_proc_copyin, pid, src, addr, n) == 0 && rd(pid, addr, back, n) == 0 &&
              memcmp(back, src, n) == 0);
    if (!ok)
        ok = (proc_copyin_paged(mdbg_copyin, pid, src, addr, n) == 0 && rd(pid, addr, back, n) == 0 &&
              memcmp(back, src, n) == 0);
    free(back);
    if (what)
        out("  %s: %zu bytes at %#lx %s\n", what, n, (unsigned long)addr, ok ? "written" : "FAILED");
    return ok ? 0 : -1;
}
static int set_got(pid_t pid, uintptr_t got, uint64_t value, const char *what) {
    int stopped = (kill(pid, SIGSTOP) == 0);
    if (stopped)
        for (int i = 0; i < 100 && proc_stopped(pid) != 1; i++)
            sleep_ms(2);
    const int r = wr(pid, got, &value, 8, what);
    if (stopped)
        for (int i = 0; i < 10; i++) {
            kill(pid, SIGCONT);
            sleep_ms(4);
            if (proc_stopped(pid) == 0)
                break;
        }
    return r;
}
static uintptr_t lib_sym(pid_t pid, const char *const *libs, int nlibs, const char *sym) {
    for (int i = 0; i < nlibs; i++) {
        uint32_t h = 0;
        if (kernel_dynlib_handle(pid, libs[i], &h) == 0) {
            const intptr_t a = kernel_dynlib_dlsym(pid, h, sym);
            if (a)
                return (uintptr_t)a;
        }
    }
    return 0;
}

/* resolve a symbol by its 11-char NID (the module import path, kernel_dynlib_resolve).
 * dlsym-by-name does not reliably resolve the POSIX libc exports (malloc/free/...), so the
 * system allocator the module forwards small allocations to is resolved by NID here. */
static uintptr_t lib_nid(pid_t pid, const char *const *libs, int nlibs, const char *nid) {
    for (int i = 0; i < nlibs; i++) {
        uint32_t h = 0;
        if (kernel_dynlib_handle(pid, libs[i], &h) == 0 && h != 0) {
            const intptr_t a = kernel_dynlib_resolve(pid, h, nid);
            if (a)
                return (uintptr_t)a;
        }
    }
    return 0;
}

/* vaddr -> file offset within the embedded ELF, via the PT_LOAD segment that contains it */
static uint64_t v2off(const Elf64_Phdr *ph, int phnum, uint64_t vaddr) {
    for (int i = 0; i < phnum; i++)
        if (ph[i].p_type == PT_LOAD && vaddr >= ph[i].p_vaddr && vaddr < ph[i].p_vaddr + ph[i].p_filesz)
            return ph[i].p_offset + (vaddr - ph[i].p_vaddr);
    return UINT64_MAX;
}

/* decode_id: reverse of the tool's encode_id (base64 alphabet "A-Za-z0-9+-") */
static int decode_id(const char *s) {
    static const char *alpha = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    int v = 0;
    for (; *s; s++) {
        const char *p = strchr(alpha, *s);
        if (!p)
            return -1;
        v = v * 64 + (int)(p - alpha);
    }
    return v;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN); /* a dropped 9021 client must not kill the loader mid-run */
    out("m3b2c: load a real SCE module (with imports) into GTA VI and resolve its imports\n");
    raise_rights();
    const pid_t pid = find_game();
    if (pid <= 0) {
        out("GTA VI not running\nm3b2c: done\n");
        return 1;
    }
    (void)unlink(MARKER_PATH);

    /* write the player's Lossless.dll to /data so the module can load its shaders */
#if M3B3C_EMBED_DLL
    {
        mkdir("/data/gta6-lsfg", 0777);
        int fd = open("/data/gta6-lsfg/Lossless.dll", O_WRONLY | O_CREAT | O_TRUNC, 0777);
        if (fd < 0) {
            out("WARNING: could not write /data/gta6-lsfg/Lossless.dll (errno %d); the module will fail to load shaders\n", errno);
        } else {
            const size_t n = (size_t)(_binary_lossless_bin_end - _binary_lossless_bin_start);
            size_t off = 0;
            while (off < n) {
                ssize_t w = write(fd, _binary_lossless_bin_start + off, n - off);
                if (w <= 0)
                    break;
                off += (size_t)w;
            }
            close(fd);
            out("wrote /data/gta6-lsfg/Lossless.dll (%zu bytes)\n", off);
        }
    }
#else
    out("using the Lossless.dll already in /data/gta6-lsfg (not embedded in this build)\n");
#endif

    /* ---- parse the ELF header ---- */
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)testmod;
    if (testmod_len < sizeof(*eh) || eh->e_ident[0] != 0x7f || eh->e_ident[1] != 'E' || eh->e_ident[2] != 'L' ||
        eh->e_ident[3] != 'F' || eh->e_ident[4] != 2 || eh->e_machine != EM_X86_64) {
        out("ABORT: embedded module is not a valid x86_64 ELF\nm3b2c: done\n");
        return 1;
    }
    const Elf64_Phdr *ph = (const Elf64_Phdr *)(testmod + eh->e_phoff);

    /* ---- locate PT_DYNAMIC and collect LOAD segments ---- */
    const Elf64_Phdr *dynph = NULL;
    uint64_t min_vaddr = UINT64_MAX, max_vaddr = 0;
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type == PT_DYNAMIC)
            dynph = &ph[i];
        if (ph[i].p_type == PT_LOAD) {
            if (ph[i].p_vaddr < min_vaddr)
                min_vaddr = ph[i].p_vaddr;
            if (ph[i].p_vaddr + ph[i].p_memsz > max_vaddr)
                max_vaddr = ph[i].p_vaddr + ph[i].p_memsz;
            out("  PT_LOAD: off %#lx vaddr %#lx filesz %#lx memsz %#lx flg %#x\n", (unsigned long)ph[i].p_offset,
                (unsigned long)ph[i].p_vaddr, (unsigned long)ph[i].p_filesz, (unsigned long)ph[i].p_memsz, ph[i].p_flags);
        }
    }
    if (!dynph) {
        out("ABORT: no PT_DYNAMIC\nm3b2c: done\n");
        return 1;
    }
    const uint64_t total_size = align_up(max_vaddr - min_vaddr, 0x4000);
    const uint64_t entry_offset = eh->e_entry - min_vaddr;
    out("e_entry %#lx min_vaddr %#lx -> entry_offset %#lx, total_size %#lx\n", (unsigned long)eh->e_entry,
        (unsigned long)min_vaddr, (unsigned long)entry_offset, (unsigned long)total_size);

    /* ---- parse the dynamic table ---- */
    uint64_t strtab = 0, strsz = 0, symtab = 0, syment = 24, rela = 0, relasz = 0, init_array = 0, init_arraysz = 0;
    uint32_t needed[MAX_NEEDED];
    int n_needed = 0;
    {
        const Elf64_Dyn *d = (const Elf64_Dyn *)(testmod + dynph->p_offset);
        const int nd = (int)(dynph->p_filesz / sizeof(Elf64_Dyn));
        for (int i = 0; i < nd; i++) {
            switch (d[i].d_tag) {
            case DT_NEEDED:
                if (n_needed < MAX_NEEDED)
                    needed[n_needed++] = (uint32_t)d[i].d_un.d_val;
                break;
            case DT_STRTAB: strtab = d[i].d_un.d_ptr; break;
            case DT_STRSZ: strsz = d[i].d_un.d_val; break;
            case DT_SYMTAB: symtab = d[i].d_un.d_ptr; break;
            case DT_SYMENT: syment = d[i].d_un.d_val; break;
            case DT_RELA: rela = d[i].d_un.d_ptr; break;
            case DT_RELASZ: relasz = d[i].d_un.d_val; break;
            case DT_INIT_ARRAY: init_array = d[i].d_un.d_ptr; break;
            case DT_INIT_ARRAYSZ: init_arraysz = d[i].d_un.d_val; break;
            case DT_NULL: goto dyn_done;
            }
        }
    }
dyn_done:
    out("  dynamic: strtab %#lx strsz %#lx symtab %#lx rela %#lx relasz %#lx, %d NEEDED modules\n",
        (unsigned long)strtab, (unsigned long)strsz, (unsigned long)symtab, (unsigned long)rela,
        (unsigned long)relasz, n_needed);
    if (!strtab || !symtab || !rela) {
        out("ABORT: dynamic table missing required entries\nm3b2c: done\n");
        return 1;
    }

    const uint64_t strtab_off = v2off(ph, eh->e_phnum, strtab);
    const uint64_t symtab_off = v2off(ph, eh->e_phnum, symtab);
    const uint64_t rela_off = v2off(ph, eh->e_phnum, rela);
    if (strtab_off == UINT64_MAX || symtab_off == UINT64_MAX || rela_off == UINT64_MAX) {
        out("ABORT: could not map dynamic addresses to file offsets\nm3b2c: done\n");
        return 1;
    }
    out("  strtab at file %#lx, symtab at file %#lx, rela at file %#lx\n", (unsigned long)strtab_off,
        (unsigned long)symtab_off, (unsigned long)rela_off);

    /* ---- resolve the SetFlip GOT + symbols ---- */
    const uintptr_t base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
    uint8_t stub[6];
    int32_t disp = 0;
    if (!base || rd(pid, base + VA_SF_STUB, stub, 6) != 0 || stub[0] != 0xff || stub[1] != 0x25) {
        out("ABORT: SetFlip stub not found\nm3b2c: done\n");
        return 1;
    }
    memcpy(&disp, stub + 2, 4);
    const uintptr_t got = base + VA_SF_STUB + 6 + (intptr_t)disp;
    if (got != base + VA_SF_GOT) {
        out("ABORT: SetFlip GOT mismatch\nm3b2c: done\n");
        return 1;
    }
    const uintptr_t cave = base + VA_CAVE, data = base + VA_DATA;
    uint64_t cur = 0;
    rd(pid, got, &cur, 8);
    if (cur == cave || !cur || (cur >= base && cur < base + VA_EBOOT_END)) {
        out("ABORT: SetFlip GOT in an unexpected state (%#lx)\nm3b2c: done\n", (unsigned long)cur);
        return 1;
    }
    const char *const kl[] = {"libkernel.sprx", "libkernel_sys.sprx", "libkernel_web.sprx"};
    const char *const lc[] = {"libc.sprx", "libSceLibcInternal.sprx", "libkernel.sprx", "libkernel_sys.sprx",
                              "libkernel_web.sprx"};
    const uintptr_t create = lib_sym(pid, kl, 3, "scePthreadCreate");
    const uintptr_t usleep_fn = lib_sym(pid, kl, 3, "sceKernelUsleep");
    /* M3e: the game's own open/read/close, so the in-game thread can read the image file into its
     * region. These libkernel POSIX wrappers resolve by name (unlike the libc malloc family). */
    const uintptr_t open_fn = lib_sym(pid, kl, 3, "open");
    const uintptr_t read_fn = lib_sym(pid, kl, 3, "read");
    const uintptr_t close_fn = lib_sym(pid, kl, 3, "close");
    const uintptr_t mmap_fn = lib_sym(pid, lc, 5, "mmap");
    const uintptr_t alloc_direct = lib_sym(pid, kl, 3, "sceKernelAllocateDirectMemory");
    const uintptr_t map_direct = lib_sym(pid, kl, 3, "sceKernelMapDirectMemory");
    const uintptr_t avail_direct = lib_sym(pid, kl, 3, "sceKernelAvailableDirectMemorySize");
    /* system allocator, so the module can serve its 32 MB compile stack from direct memory.
     * Resolved by NID (the import path): dlsym-by-name does not resolve POSIX libc exports here. */
    const uintptr_t malloc_fn = lib_nid(pid, lc, 5, "gQX+4GDQjpM");   /* nid("malloc") */
    const uintptr_t free_fn = lib_nid(pid, lc, 5, "tIhsqj0qsFE");     /* nid("free") */
    const uintptr_t calloc_fn = lib_nid(pid, lc, 5, "2X5agFjKxMc");   /* nid("calloc") */
    const uintptr_t realloc_fn = lib_nid(pid, lc, 5, "Y7aJ1uydPMo");  /* nid("realloc") */
    const uintptr_t posix_memalign_fn = lib_nid(pid, lc, 5, "cVSk9y8URbc"); /* nid("posix_memalign") */
    out("  system allocator: malloc %#lx free %#lx calloc %#lx realloc %#lx posix_memalign %#lx\n",
        (unsigned long)malloc_fn, (unsigned long)free_fn, (unsigned long)calloc_fn,
        (unsigned long)realloc_fn, (unsigned long)posix_memalign_fn);
    if (!create || (!mmap_fn && !(alloc_direct && map_direct))) {
        out("ABORT: required symbols not resolved (scePthreadCreate %#lx, mmap %#lx, alloc %#lx map %#lx)\nm3b2c: done\n",
            (unsigned long)create, (unsigned long)mmap_fn, (unsigned long)alloc_direct, (unsigned long)map_direct);
        return 1;
    }

    /* ---- install the hook + shared struct ---- */
    static uint8_t blob[TB_THREAD_OFF + (ONE_VA_STUB - LAYOUT_CODE_B)];
    if (threadblob_blob_len <= TB_THREAD_OFF || threadblob_blob_len > sizeof(blob)) {
        out("ABORT: threadblob is %u bytes, not a SetFlip hook + thread part that fit\nm3b2c: done\n",
            threadblob_blob_len);
        return 1;
    }
    memcpy(blob, threadblob_blob, threadblob_blob_len);
    int nph = 0;
    for (unsigned i = 0; i + 8 <= threadblob_blob_len; i++) {
        uint64_t v;
        memcpy(&v, blob + i, 8);
        if (v == A_PLACEHOLDER) {
            uint64_t da = data;
            memcpy(blob + i, &da, 8);
            nph++;
        }
    }
    if (nph != 1) {
        out("ABORT: placeholder x%d (need 1)\nm3b2c: done\n", nph);
        return 1;
    }
    struct alloc_shared s;
    memset(&s, 0, sizeof(s));
    s.magic = A_MAGIC;
    s.orig_setflip = cur;
    s.fn_create = create;
    s.fn_usleep = usleep_fn;
    s.fn_mmap = mmap_fn;
    s.fn_alloc_direct = alloc_direct;
    s.fn_map_direct = map_direct;
    s.fn_avail_direct = avail_direct;
    s.fn_malloc = malloc_fn;
    s.fn_free = free_fn;
    s.fn_calloc = calloc_fn;
    s.fn_realloc = realloc_fn;
    s.fn_posix_memalign = posix_memalign_fn;
    s.thread_entry_addr = cave + THREAD_ENTRY_OFF;
    s.alloc_size = total_size;
    s.entry_offset = entry_offset;
    s.run = 1;
    /* 13.00: the SetFlip hook (a_sf, the game's flip thread) allocates this device-memory pool late,
     * where a big map works and does not starve the game; the module hands it to the driver. 1.25 GiB. */
    s.pool_bytes = 0x50000000ULL;
    /* the module writes its own marker; open/write/close fn pointers are not used by module_start */
    s.fn_open = 0;
    s.fn_write = 0;
    s.fn_close = 0;
#if G6_INPROC_LOAD
    /* in-process load: hand the thread the file functions + the image path (filled after ldbase) */
    if (!open_fn || !read_fn || !close_fn) {
        out("ABORT: in-process load needs open/read/close (open %#lx read %#lx close %#lx); nothing "
            "written\nm3b2c: done\n",
            (unsigned long)open_fn, (unsigned long)read_fn, (unsigned long)close_fn);
        return 1;
    }
    s.fn_open = open_fn;
    s.fn_read = read_fn;
    s.fn_close = close_fn;
    /* total_size is known already; set it now so the thread (which tests image_size right after it
     * allocates) always takes the file-load path and waits for image_ready. */
    s.image_size = total_size;
    {
        const char *p = IMAGE_PATH;
        size_t k = 0;
        for (; p[k] && k < sizeof(s.path) - 1; k++)
            s.path[k] = p[k];
        s.path[k] = 0;
    }
#else
    (void)open_fn;
    (void)read_fn;
    (void)close_fn;
#endif
    /* 13.00 late placement: read the reghook's measurements (dms + availability). If it pre-allocated
     * a module region (REGHOOK_ALLOC build) use it; otherwise the flip hook allocates late with
     * searchEnd = dms, after the game's 6.2 GiB block exists. */
    {
        struct reg_shared rs;
        if (rd(pid, base + VA_REG_DATA, &rs, sizeof(rs)) == 0 && rs.magic == REG_MAGIC) {
            s.dms = (uint64_t)rs.dms;
            if (rs.mod_region != 0 && rs.mod_region_bytes >= total_size) {
                s.alloc_pre = rs.mod_region;
                s.pool_base = rs.pool_base;   /* the driver's device-memory pool (mapped early) */
                s.pool_bytes = rs.pool_bytes;
                out("  using the reghook's pre-allocated module region: %#lx (%#lx bytes, need %#lx); pool %#lx (%#lx)\n",
                    (unsigned long)rs.mod_region, (unsigned long)rs.mod_region_bytes, (unsigned long)total_size,
                    (unsigned long)rs.pool_base, (unsigned long)rs.pool_bytes);
            } else {
                out("  no pre-allocated module region (region %#lx bytes %#lx) -> late alloc with dms %#llx\n",
                    (unsigned long)rs.mod_region, (unsigned long)rs.mod_region_bytes, (unsigned long long)rs.dms);
            }
        } else {
            out("  no reg_shared (magic %#lx) -> late alloc with fallback range\n", (unsigned long)rs.magic);
        }
    }
    /* two pieces: the gap between the SetFlip hook part and the thread part is another mod's code (reg_shared.h) */
    if (wr(pid, data, &s, sizeof(s), "shared struct") != 0 || wr(pid, cave, blob, TB_SF_MAX, "threadblob hook") != 0 ||
        wr(pid, cave + TB_THREAD_OFF, blob + TB_THREAD_OFF, threadblob_blob_len - TB_THREAD_OFF, "threadblob thread") != 0) {
        out("ABORT: install writes failed\nm3b2c: done\n");
        return 1;
    }
    if (set_got(pid, got, cave, "GOT -> one-shot hook") != 0) {
        out("ABORT: GOT swap failed\nm3b2c: done\n");
        return 1;
    }

    /* ---- wait for the thread to mmap ---- */
    out("thread entry at %#lx; waiting for its mmap...\n", (unsigned long)(cave + THREAD_ENTRY_OFF));
    int waited = 0;
    for (; waited < 1800; waited++) {
        sleep_ms(100);
        rd(pid, data, &s, sizeof(s));
        if (s.alloc_done)
            break;
        if (proc_stopped(pid) < 0) {
            out("game gone\nm3b2c: done\n");
            return 1;
        }
    }
    rd(pid, data, &s, sizeof(s));
    out("after %d ms: created %lu rc %ld tid %#lx | alloc_done %lu alloc_base %#lx alloc_errno %ld\n", waited * 100,
        (unsigned long)s.created, (long)s.create_rc, (unsigned long)s.tid, (unsigned long)s.alloc_done,
        (unsigned long)s.alloc_base, (long)s.alloc_errno);
    out("  SetFlip-hook (late, game thread) alloc: sf_mod_rc %ld sf_pool_rc %ld alloc_pre %#lx pool_base %#lx\n",
        (long)s.sf_mod_rc, (long)s.sf_pool_rc, (unsigned long)s.alloc_pre, (unsigned long)s.pool_base);
    out("  probe: first rc %#llx size %#llx (%llu MiB) phys %#llx | last rc %#llx size %#llx (%llu MiB) phys %#llx\n",
        (unsigned long long)s.first_avail_rc, (unsigned long long)s.first_avail_size,
        (unsigned long long)(s.first_avail_size >> 20), (unsigned long long)s.first_avail_phys,
        (unsigned long long)s.avail_rc, (unsigned long long)s.avail_size, (unsigned long long)(s.avail_size >> 20),
        (unsigned long long)s.avail_phys);
    if (!s.alloc_done || !s.alloc_base || s.alloc_base == (uint64_t)-1) {
        out("thread did not allocate (alloc_base %#lx errno %ld); nothing written\nm3b2c: done\n",
            (unsigned long)s.alloc_base, (long)s.alloc_errno);
        goto restore;
    }
    const uintptr_t ldbase = (uintptr_t)s.alloc_base; /* maps to min_vaddr */

#if G6_INPROC_LOAD
    /* in-process load: the region is filled by the in-game thread, not by a cross-process write, so
     * any load address is fine. Build the fully-relocated image in our own memory first. */
    out("in-process load: assembling the relocated image locally for ldbase %#lx\n", (unsigned long)ldbase);
    uint8_t *const img = (uint8_t *)calloc(1, total_size);
    if (!img) {
        out("ABORT: no memory for the local image (%#lx bytes); nothing written\nm3b2c: done\n",
            (unsigned long)total_size);
        goto restore;
    }
#define IMG_AT(dst) (img + ((uintptr_t)(dst) - ldbase))
#else
    /* load-address guard (2026-11-28, external-write path only): every clean cross-process load landed
     * at 0x2080e0000 (m2inj-hooked, 11.40) or 0x200160000 (un-hooked). Other addresses wedged the
     * console inside the first segment copy. Stop before writing a byte at an unproven address.
     * -DG6_ANY_LOAD_ADDRESS skips it. */
#ifndef G6_ANY_LOAD_ADDRESS
    if (ldbase != 0x2080e0000ull && ldbase != 0x200160000ull) {
        out("GUARD: load address %#lx was never a clean load (only 0x2080e0000 / 0x200160000 were): stopping before "
            "the segment copy, nothing written. Relaunch the game before the next send.\n", (unsigned long)ldbase);
        goto restore;
    }
#endif
#endif

    /* run the module's C++ static ctors (init_array) before its entry - set into the shared struct now ldbase is known */
    if (init_array && init_arraysz) {
        const uint64_t ia_addr = ldbase + (init_array - min_vaddr);
        const uint64_t ia_count = init_arraysz / 8;
        wr(pid, data + __builtin_offsetof(struct alloc_shared, init_array_addr), &ia_addr, 8, NULL);
        wr(pid, data + __builtin_offsetof(struct alloc_shared, init_array_count), &ia_count, 8, NULL);
        out("  init_array: %lu entries at %#lx\n", (unsigned long)ia_count, (unsigned long)ia_addr);
    }

    /* ---- copy segments + zero bss ---- */
    {
        uint8_t *zero = NULL;
        size_t zero_len = 0;
        for (int i = 0; i < eh->e_phnum; i++) {
            if (ph[i].p_type != PT_LOAD)
                continue;
            const uintptr_t dst = ldbase + (ph[i].p_vaddr - min_vaddr);
#if G6_INPROC_LOAD
            /* into the local image; bss is already zero (calloc) */
            if (ph[i].p_filesz)
                memcpy(IMG_AT(dst), testmod + ph[i].p_offset, ph[i].p_filesz);
            (void)zero;
            (void)zero_len;
            continue;
#else
            if (ph[i].p_filesz &&
                wr(pid, dst, testmod + ph[i].p_offset, ph[i].p_filesz, "segment") != 0) {
                out("ABORT: segment copy failed\n");
                goto restore;
            }
            const size_t bss = (size_t)(ph[i].p_memsz - ph[i].p_filesz);
            if (bss > 0) {
                if (!zero || zero_len < bss) {
                    free(zero);
                    zero_len = bss;
                    zero = calloc(1, zero_len);
                }
                if (wr(pid, dst + ph[i].p_filesz, zero, bss, "bss") != 0) {
                    out("ABORT: bss zeroing failed\n");
                    free(zero);
                    goto restore;
                }
            }
#endif
        }
        free(zero);
    }

    /* ---- apply relocations (RELATIVE + GLOB_DAT/JUMP_SLOT imports) ---- */
    {
        const int nrela = (int)(relasz / sizeof(Elf64_Rela));
        int rel_applied = 0, imp_applied = 0, imp_failed = 0;
        for (int i = 0; i < nrela; i++) {
            Elf64_Rela r;
            memcpy(&r, testmod + rela_off + (uint64_t)i * sizeof(Elf64_Rela), sizeof(r));
            const uint32_t type = ELF64_R_TYPE(r.r_info);
            const uintptr_t dst = ldbase + (r.r_offset - min_vaddr);
            if (type == R_X86_64_RELATIVE) {
                const uint64_t value = ldbase + (uint64_t)r.r_addend - min_vaddr;
#if G6_INPROC_LOAD
                memcpy(IMG_AT(dst), &value, 8);
                rel_applied++;
#else
                if (wr(pid, dst, &value, 8, NULL) != 0)
                    out("  reloc RELATIVE @%#lx FAILED\n", (unsigned long)r.r_offset);
                else
                    rel_applied++;
#endif
            } else if (type == R_X86_64_GLOB_DAT || type == R_X86_64_JUMP_SLOT || type == R_X86_64_64) {
                const uint32_t symidx = ELF64_R_SYM(r.r_info);
                Elf64_Sym sym;
                memcpy(&sym, testmod + symtab_off + (uint64_t)symidx * syment, sizeof(sym));
                const char *mangled = (sym.st_name < strsz) ? (const char *)(testmod + strtab_off + sym.st_name) : "";
                /* mangled = NID#LIBID#MODULEID */
                const char *h1 = strchr(mangled, '#');
                const char *h2 = h1 ? strchr(h1 + 1, '#') : NULL;
                if (!h1 || !h2) {
                    out("  import sym[%u] bad name '%s'\n", symidx, mangled);
                    imp_failed++;
                    continue;
                }
                const int module_id = decode_id(h2 + 1);
                if (module_id < 1 || module_id > n_needed) {
                    out("  import sym[%u] module_id %d out of range\n", symidx, module_id);
                    imp_failed++;
                    continue;
                }
                /* soname for module_id: the module_id-th DT_NEEDED (1-based) */
                char soname[64];
                {
                    const char *nm = (needed[module_id - 1] < strsz)
                                         ? (const char *)(testmod + strtab_off + needed[module_id - 1])
                                         : "";
                    size_t k = 0;
                    for (; nm[k] && k < sizeof(soname) - 1; k++)
                        soname[k] = nm[k];
                    soname[k] = 0;
                    /* the module records ".prx"; kernel_dynlib_handle wants ".sprx" */
                    const size_t sl = strlen(soname);
                    if (sl >= 4 && strcmp(soname + sl - 4, ".prx") == 0)
                        strcpy(soname + sl - 4, ".sprx");
                }
                char nid[32];
                {
                    size_t nlen = (size_t)(h1 - mangled);
                    if (nlen >= sizeof(nid))
                        nlen = sizeof(nid) - 1;
                    memcpy(nid, mangled, nlen);
                    nid[nlen] = 0;
                }
                uint32_t h = 0;
                intptr_t addr = 0;
                if (kernel_dynlib_handle(pid, soname, &h) == 0 && h != 0)
                    addr = kernel_dynlib_resolve(pid, h, nid);
                if (addr) {
                    const uint64_t value = (uint64_t)addr + (uint64_t)r.r_addend; /* GLOB_DAT/64: S + addend */
#if G6_INPROC_LOAD
                    memcpy(IMG_AT(dst), &value, 8); /* per-import log suppressed (hundreds) */
                    imp_applied++;
#else
                    if (wr(pid, dst, &value, 8, NULL) == 0) {
                        imp_applied++;
                        out("  import sym[%u] %s (mod %s) -> %#lx\n", symidx, nid, soname, (unsigned long)addr);
                    } else {
                        imp_failed++;
                    }
#endif
                } else {
                    out("  import sym[%u] %s (mod %s) NOT RESOLVED\n", symidx, nid, soname);
                    imp_failed++;
                }
            }
        }
        out("relocations: %d RELATIVE, %d imports resolved, %d failed\n", rel_applied, imp_applied, imp_failed);
        if (imp_failed > 0) {
            out("ABORT: some imports failed to resolve\n");
#if G6_INPROC_LOAD
            free(img); /* gta6fg.c stays running across launches */
#endif
            goto restore;
        }
    }

#if G6_INPROC_LOAD
    /* ---- in-process load: write the assembled image, then let the in-game thread read it into its
     * own region (no cross-process write of that region). Verify by fnv1a-64 checksum. ---- */
    {
        mkdir("/data/gta6-lsfg", 0777);
        int fd = open(IMAGE_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0777);
        if (fd < 0) {
            out("ABORT: cannot write %s (errno %d)\n", IMAGE_PATH, errno);
            free(img);
            goto restore;
        }
        uint64_t woff = 0;
        while (woff < total_size) {
            const ssize_t w = write(fd, img + woff, (size_t)(total_size - woff));
            if (w <= 0)
                break;
            woff += (uint64_t)w;
        }
        close(fd);
        if (woff != total_size) {
            out("ABORT: short image write (%lu/%lu)\n", (unsigned long)woff, (unsigned long)total_size);
            free(img);
            goto restore;
        }
        uint64_t sum = 1469598103934665603ULL; /* fnv1a-64 of the image */
        for (uint64_t i = 0; i < total_size; i++) {
            sum ^= (uint64_t)img[i];
            sum *= 1099511628211ULL;
        }
        free(img);
        out("  image: %lu bytes -> %s, fnv1a %#lx; signalling the thread to read it\n",
            (unsigned long)total_size, IMAGE_PATH, (unsigned long)sum);
        const uint64_t one = 1;
        wr(pid, data + __builtin_offsetof(struct alloc_shared, image_ready), &one, 8, NULL);
        int w2 = 0;
        for (; w2 < 300; w2++) { /* up to 30 s for the thread to read ~21 MB */
            sleep_ms(100);
            rd(pid, data, &s, sizeof(s));
            if (s.image_loaded)
                break;
            if (proc_stopped(pid) < 0) {
                out("game gone during the image read\nm3b2c: done\n");
                return 1;
            }
        }
        out("  thread image_loaded %lu, checksum %#lx (payload %#lx)\n", (unsigned long)s.image_loaded,
            (unsigned long)s.image_checksum, (unsigned long)sum);
        if (s.image_loaded != 1) {
            out("ABORT: the thread did not fully read the image (status %lu: 2=short 3=open-failed 0=timeout)\n",
                (unsigned long)s.image_loaded);
            goto restore;
        }
        if (s.image_checksum != sum) {
            out("ABORT: image checksum mismatch (thread %#lx vs payload %#lx)\n",
                (unsigned long)s.image_checksum, (unsigned long)sum);
            goto restore;
        }
        out("  image verified in the game's region (in-process load OK)\n");
    }
#endif

    /* ---- permissions: whole-region RWX (data writable AND executable, for the driver's globals) ----
     * kernel_mprotect walks the game's vm map from outside while the game keeps mapping memory, and now and then
     * fails (-1). Once, on 13.60, module_start then ran on the still non-executable region and the game crashed;
     * the next launch worked. Retry, and never call in on failure. */
    {
        int mp = -1, tries = 0;
        while (mp != 0 && tries < 20) {
            if (tries++)
                sleep_ms(50);
            mp = kernel_mprotect(pid, (intptr_t)ldbase, total_size, PROT_READ | PROT_WRITE | PROT_EXEC);
        }
        out("  mprotect whole region %#lx..%#lx RWX -> %d (try %d)\n", (unsigned long)ldbase,
            (unsigned long)(ldbase + total_size), mp, tries);
        if (mp != 0) {
            out("ABORT: could not make the module region executable; frame generation not started\n");
            goto restore;
        }
    }

#if RUN_ENTRY
    /* ---- run module_start ---- */
#if !G6_INPROC_LOAD
    { /* external-write path: dump a few GOT entries (reads the region from outside) */
        uint64_t g0 = 0, g1 = 0, g2 = 0, e0 = 0;
        rd(pid, ldbase + 0x8000, &g0, 8);
        rd(pid, ldbase + 0x8008, &g1, 8);
        rd(pid, ldbase + 0x8010, &g2, 8);
        rd(pid, ldbase + 0x10, &e0, 8);
        out("  pre-call: GOT open=%#lx write=%#lx close=%#lx | entry[0x10]=%#lx\n", (unsigned long)g0,
            (unsigned long)g1, (unsigned long)g2, (unsigned long)e0);
    }
#endif
    {
        const uint64_t one = 1;
        wr(pid, data + __builtin_offsetof(struct alloc_shared, blob_ready), &one, 8, NULL);
    }
    waited = 0;
    /* the full LSFG bring-up compiles ~76 pipelines: ~11 s on 11.40, ~3 min on 13.00 under the backport
     * shim (run m3b3c-bringup-20261128-072016), then the frame loop's warm-up. Wait up to 6 min: giving up
     * early restores the GOT and reports a failure while module_start is still working. */
    for (; waited < 3600; waited++) {
        sleep_ms(100);
        rd(pid, data, &s, sizeof(s));
        if (s.called)
            break;
        if (proc_stopped(pid) < 0) {
            out("game gone\n");
            {
                int fd = open(MARKER_PATH, O_RDONLY);
                if (fd >= 0) {
                    out("  marker WAS written before the crash -> module_start ran open/write/close and crashed after\n");
                    close(fd);
                } else {
                    out("  marker NOT present -> module_start crashed before/during its open call\n");
                }
                fd = open("/data/gta6-lsfg-step.txt", O_RDONLY);
                if (fd >= 0) {
                    char b[3] = {0, 0, 0};
                    const ssize_t n = read(fd, b, 2);
                    if (n > 0)
                        out("  last step marker: '%.*s'\n", (int)n, b);
                    close(fd);
                }
            }
            return 1;
        }
    }
    rd(pid, data, &s, sizeof(s));
    out("called %lu call_result %ld (module_start returns 0)\n", (unsigned long)s.called, (long)s.call_result);

    {
        int fd = open(MARKER_PATH, O_RDONLY);
        if (fd >= 0) {
            char m[128];
            ssize_t n = read(fd, m, sizeof(m) - 1);
            close(fd);
            if (n > 0)
                m[n] = 0;
            out("marker file exists: \"%s\"\n", n > 0 ? m : "");
        } else {
            out("marker file not present (open errno %d)\n", errno);
        }
    }

    if (s.called && s.call_result == 0) {
        int fd = open(MARKER_PATH, O_RDONLY);
        if (fd >= 0) {
            close(fd);
            out("SUCCESS: a real SCE module (with resolved imports) loaded and ran inside GTA VI. M3b-2c done.\n");
        } else {
            out("module_start returned but the marker was not written (an import may have been mis-resolved).\n");
        }
    } else if (s.called) {
        out("module_start returned %ld (expected 0).\n", (long)s.call_result);
    } else {
        out("module_start never returned within 6 min (hung or crashed - check /data/gta6-lsfg-dbg.txt).\n");
    }
#else
    {
        uint64_t g0 = 0, g1 = 0, g2 = 0, e0 = 0;
        rd(pid, ldbase + 0x8000, &g0, 8);
        rd(pid, ldbase + 0x8008, &g1, 8);
        rd(pid, ldbase + 0x8010, &g2, 8);
        rd(pid, ldbase + 0x10, &e0, 8);
        out("  DRY RUN: GOT open=%#lx write=%#lx close=%#lx | entry[0x10]=%#lx\n", (unsigned long)g0,
            (unsigned long)g1, (unsigned long)g2, (unsigned long)e0);
    }
    out("dry run: module mapped, relocations applied, imports resolved; module_start NOT called.\n");
#endif

restore:
    {
        const uint64_t zero = 0;
        wr(pid, data + __builtin_offsetof(struct alloc_shared, run), &zero, 8, NULL);
        sleep_ms(100);
        if (s.called && s.call_result == 0) {
            /* M3d: the module's frame loop owns the SetFlip GOT from here (its hook restores
             * the original itself when its burst ends); restoring here would kill it. */
            out("GOT left to the module's frame loop (its hook restores it when done)\nm3b2c: done\n");
            return 0;
        }
        set_got(pid, got, cur, "GOT -> original");
    }
    out("restored (thread asked to stop)\nm3b2c: done\n");
    return 0;
}
