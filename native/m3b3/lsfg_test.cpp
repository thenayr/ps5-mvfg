/* lsfg_test.cpp - M3c step 1: stand up the full LSFG backend inside GTA VI (device + VMA + Lossless.dll shaders +
 * Backend::Create). Uses the VKLoader function pointers (the driver's vk* are dynamic via vk_icdGetInstanceProcAddr).
 * Writes /data/gta6-lsfg-ok.txt on success. frame_format R8G8B8A8 (the game's buffers are 32bpp, see M2a); 3840x2160.
 */
#include "GS/Renderers/Vulkan/VKLoader.h"
#include "lsfg_backend.h"
#include "lossless_dll.h"

#include "alloc_shared.h"

/* 13.00: the driver's entry point to take a pre-mapped device-memory pool (patch_driver_pool.py). */
extern "C" void ps5vk_gta6_set_pool(void *base, uint64_t bytes);

#include "dispatch_spv.h"

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#include <ucontext.h>

#define LSFG_FOLDER "/data/gta6-lsfg"
#define LSFG_W 3840u
#define LSFG_H 2160u
#define LSFG_FORMAT VK_FORMAT_R8G8B8A8_UNORM

static int write_marker(const char *s)
{
    int fd = open("/data/gta6-lsfg-ok.txt", O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd < 0)
        return -1;
    const char *p = s;
    while (*p)
        (void)!write(fd, p++, 1);
    close(fd);
    return 0;
}

/* write a single-digit step to /data/gta6-lsfg-step.txt so a crash is localised */
static void mark(int n)
{
    int fd = open("/data/gta6-lsfg-step.txt", O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd >= 0)
    {
        char b = (char)('0' + (n % 10));
        (void)!write(fd, &b, 1);
        close(fd);
    }
}

/* two-digit step marker, callable from the LSFG sources (e.g. lsfg_backend.cpp) */
extern "C" void lsfg_mark(int n)
{
    int fd = open("/data/gta6-lsfg-step.txt", O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd >= 0)
    {
        char b[2] = {(char)('0' + (n / 10) % 10), (char)('0' + (n % 10))};
        (void)!write(fd, b, 2);
        close(fd);
    }
}

/* the app_crt C runtime init, linked but invoked manually (module_start is the entry, not _start) */
extern "C" void _init_env(void *process_parameters);
extern "C" void _init(void);

/* the module allocator (heap.cpp): routes large allocations to direct memory */
extern "C" void lsfg_heap_init(void *(*)(size_t), void (*)(void *), void *(*)(size_t, size_t),
                               void *(*)(void *, size_t), int (*)(void **, size_t, size_t));

/* write a 64-bit value as 16 hex chars */
static void hex64(char *out, uint64_t v)
{
    static const char digits[] = "0123456789abcdef";
    for (int i = 15; i >= 0; i--)
        *out++ = digits[(v >> (i * 4)) & 0xf];
}

/* append up to 8 values as one line to /data/gta6-lsfg-heap.txt (fd-level) */
static void heap_dump(const uint64_t *vals, int n)
{
    int fd = open("/data/gta6-lsfg-heap.txt", O_WRONLY | O_CREAT | O_APPEND, 0777);
    if (fd >= 0)
    {
        char buf[8 * 17];
        char *p = buf;
        for (int i = 0; i < n && i < 8; i++)
        {
            hex64(p, vals[i]);
            p += 16;
            *p++ = (i == n - 1) ? '\n' : ' ';
        }
        (void)!write(fd, buf, (size_t)(p - buf));
        close(fd);
    }
}

/* SIGSEGV handler: dump siginfo + the full mcontext so the fault state is captured raw
 * (also validates the SDK's ucontext/siginfo layout against what the kernel writes) */
static void crash_handler(int sig, siginfo_t *si, void *ctx)
{
    int fd = open("/data/gta6-lsfg-crash.txt", O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd >= 0)
    {
        ucontext_t *uc = (ucontext_t *)ctx;
        char buf[640];
        char *p = buf;
        const uint64_t v[28] = {
            /* siginfo */
            (uint64_t)(si ? (uint64_t)(unsigned)si->si_signo : 0),
            (uint64_t)(si ? (uint64_t)(unsigned)si->si_code : 0),
            (uint64_t)(si ? (uint64_t)(unsigned)si->si_errno : 0),
            (uint64_t)(si ? (uint64_t)si->si_addr : 0),
            /* mcontext, in struct order */
            (uint64_t)uc->uc_mcontext.mc_onstack,
            (uint64_t)uc->uc_mcontext.mc_rdi,
            (uint64_t)uc->uc_mcontext.mc_rsi,
            (uint64_t)uc->uc_mcontext.mc_rdx,
            (uint64_t)uc->uc_mcontext.mc_rcx,
            (uint64_t)uc->uc_mcontext.mc_r8,
            (uint64_t)uc->uc_mcontext.mc_r9,
            (uint64_t)uc->uc_mcontext.mc_rax,
            (uint64_t)uc->uc_mcontext.mc_rbx,
            (uint64_t)uc->uc_mcontext.mc_rbp,
            (uint64_t)uc->uc_mcontext.mc_r10,
            (uint64_t)uc->uc_mcontext.mc_r11,
            (uint64_t)uc->uc_mcontext.mc_r12,
            (uint64_t)uc->uc_mcontext.mc_r13,
            (uint64_t)uc->uc_mcontext.mc_r14,
            (uint64_t)uc->uc_mcontext.mc_r15,
            (uint64_t)uc->uc_mcontext.mc_trapno,
            (uint64_t)uc->uc_mcontext.mc_addr,
            (uint64_t)uc->uc_mcontext.mc_err,
            (uint64_t)uc->uc_mcontext.mc_rip,
            (uint64_t)uc->uc_mcontext.mc_cs,
            (uint64_t)uc->uc_mcontext.mc_rflags,
            (uint64_t)uc->uc_mcontext.mc_rsp,
            (uint64_t)uc->uc_mcontext.mc_ss,
        };
        for (int i = 0; i < 28; i++)
        {
            hex64(p, v[i]);
            p += 16;
            *p++ = ((i % 4) == 3) ? '\n' : ' ';
        }
        (void)!write(fd, buf, (size_t)(p - buf));
        close(fd);
    }

    /* raw layout-independent dump: the kernel's siginfo + ucontext bytes, plus the
     * live call chain on the faulting thread's stack ABOVE the signal frame (caller
     * frames sit at higher addresses; module-code pointers there symbolise offline) */
    int fr = open("/data/gta6-lsfg-crash-raw.txt", O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fr >= 0)
    {
        char line[17];
        line[16] = '\n';
        const uint64_t *sq = (const uint64_t *)si;
        for (int i = 0; i < 8; i++)
        {
            hex64(line, sq[i]);
            (void)!write(fr, line, 17);
        }
        const uint64_t *uq = (const uint64_t *)ctx;
        for (int i = 0; i < 64; i++)
        {
            hex64(line, uq[i]);
            (void)!write(fr, line, 17);
        }
        /* the live caller chain: from the signal frame toward higher addresses */
        for (int i = 0; i < 512; i++)
        {
            hex64(line, uq[i]);
            (void)!write(fr, line, 17);
        }
        close(fr);
    }
    _exit(128 + sig);
}

/* the worker for the compile-stack reproduction test: just marks and returns */
static void *test_worker(void *arg)
{
    (void)arg;
    lsfg_mark(83);
    return nullptr;
}

/* ===================== M3d: the frame loop =====================
 * One generated frame per real game frame, presented on the alternate vblank.
 * The SetFlip GOT (in-process) points at flip_hook: it forwards the game's flip, CPU-copies the
 * just-flipped 4K buffer into the backend's current FrameImage (host-visible), records + submits the
 * chain, CPU-copies the generated frame out of the OutputImage (host-visible) into one of OUR
 * registered display buffers (the m2r reghook's), and sceVideoOutSubmitFlip()s it. Everything on the
 * game's own flip thread - the proven M3a/M2c pattern. */
#include <cstring>

#define GAME_BASE          0x400000ull          /* eboot image base (M0a; stable across launches) */
#define REG_STRUCT_ADDR    (GAME_BASE + REG_VA_SHARED) /* m2r reghook's reg_shared (reg_shared.h, included below) */
#define SETFLIP_GOT_ADDR   (GAME_BASE + 0xa3eb6c0) /* sceAgcDcbSetFlip GOT (VADDR 0xa3eb6c0; runtime 0xa7eb6c0 per the payload logs) */
#define BUF_BYTES_EXPECTED 33423360ull          /* 3840 * 2176 * 4 (M2a pitch/aligned height) */

extern "C" int32_t sceVideoOutSubmitFlip(int32_t handle, int32_t bufferIndex, int32_t flipMode, int64_t flipArg);
/* rate 0 = every vblank (60 Hz), 1 = every 2nd (30 Hz: the game's own lock, interval 2 - 1) */
extern "C" int32_t sceVideoOutSetFlipRate(int32_t handle, int32_t rate);
extern "C" void ps5vk_flush_cpu_cache(const void *address, size_t bytes); /* linked into the module */
extern "C" int mprotect(void *addr, size_t len, int prot);                /* the rtld's own tool for this page */
extern "C" int setenv(const char *name, const char *value, int overwrite); /* the game's environ is ours to extend */

/* the m2r reghook's resident struct, read in-process: the REAL header (native/m2r/reg_shared.h, staged
 * by setup.sh), so the module and the m2inj that wrote it share one layout. A hand-kept copy stood here
 * with the 11.40 layout; reg_shared.h then gained fn_mmap, mirror_rec, want_mod_region and mod_mem_type
 * near the top, so on 13.00 every later field read 4 slots off ("expanded" was buf_virt[3]) and the loop
 * refused to arm with return 12 (run fg60-20261128-0733). Rebuild m2inj and the module together. */
#include "reg_shared.h"
#define REG_MAGIC_MIRROR REG_MAGIC

static lsfg::Backend *g_backend = nullptr;
static VkDevice g_vkdevice = VK_NULL_HANDLE;
static VmaAllocator g_allocator = VK_NULL_HANDLE;
static VkQueue g_queue = VK_NULL_HANDLE;
static VkCommandPool g_pool = VK_NULL_HANDLE;
static VkCommandBuffer g_cmd = VK_NULL_HANDLE;
static uint32_t g_qf = 0;

static uint64_t g_orig_setflip = 0;
/* the game's two display buffers, read live from the reghook's struct: the game may register new ones later (13.60
 * with HDR output: a new buffer 0 at its third registration), and the reghook records every registration */
static inline uint64_t game_buf(uint32_t i)
{
    return ((volatile struct reg_shared *)REG_STRUCT_ADDR)->game_bufs[i & 1u];
}
static uint64_t g_our_bufs[4] = {0, 0, 0, 0};
static uint64_t g_our_start = 2;
static uint64_t g_buf_bytes = BUF_BYTES_EXPECTED;
static bool g_loop_ready = false;
/* the frame worker's stack ((b3) in module_start): static, page aligned, in the module's own image */
alignas(0x4000) static uint8_t g_worker_stack[8u * 1024u * 1024u];
extern "C" void lsfg_heap_stats(int *tries, int *chunks, int32_t *alloc_rc, int32_t *map_rc, int *records);
static volatile bool g_stopped = false;
/* an error stop (device lost, AGC refused, a flip failed): the toggle never re-arms after one */
static volatile bool g_fatal = false;
/* 0 = no limit: frame generation runs until the game exits or the owner toggles it off
 * (native/tools/fg_toggle.py: the directory /data/gta6-fg-off). 1800 was the 60 s burst. */
static uint64_t g_burst_left = 0;

/* ---- the worker hand-off (run 223119: the chain completes from a module thread and hangs
 * only when submitted from the game's flip thread, which it then blocks). The hook publishes
 * "frame N is in buffer i" in a 4-slot ring and returns; frame_worker does everything else. */
struct flip_slot
{
    uint64_t handle, buf, mode, arg;
};
static flip_slot g_flip_slots[4];
static volatile uint64_t g_flip_seq = 0; /* written by the hook only (the game's flip thread) */
static uint64_t g_hook_calls = 0, g_skipped = 0;
static int g_worker_rc = -99;
/* the tiled, CPU-mapped present image: the chain's linear output is copied into it (ps5vk's CPU
 * image copy, the image's own texel map) so the copy-out lands in the display buffers' tiled
 * layout - the same 64KB_R_X layout the frame images take the game's frames in */
static VkImage g_present = VK_NULL_HANDLE;
static void *g_present_mapped = nullptr;
static int g_present_state = 0; /* 1 tiled present image, -1 none (linear output copied as is) */
static bool g_present_fresh = true;

/* ---- the flip budget (run 225221): the game locks itself to 30 with sceVideoOutSetFlipRate(h, 1),
 * and every flip on the handle - ours too - spends that 30 Hz, so each generated frame we showed
 * cost the game one (it fell to ~15 fps). While the loop runs: flip rate 0 (60 Hz) and the 30 fps
 * lock moves into the SetFlip hook (a frame limiter on the game's own flip thread: it waits for a
 * deadline, never for the GPU). Restored to rate 1 when the loop stops. */
#define FRAME_PERIOD_NS 33333333ull
#define NS_TO_TSC(ns) ((ns) * 1596ull / 1000ull)
static volatile int64_t g_handle = -1;
static int32_t g_rate_rc = 1, g_rate_restore_rc = 1; /* 1 = not called yet */
/* the game's own flip rate, restored when the loop stops: 1 = its 30 fps lock at 60 Hz (the paced loop);
 * loop_label_multi.inc's measure_refresh sets 2 for a 40 fps base at 120 Hz */
static int32_t g_game_flip_rate = 1;
static int32_t g_reg_handle = -1; /* the game's VideoOut handle, from m2inj's struct (its RegisterBuffers2 call) */
static uint64_t g_rate_calls = 0;
static uint64_t g_last_flip_tsc = 0, g_limit_wait_ns = 0, g_limited = 0;
static uint64_t g_loop_start_tsc = 0, g_loop_end_tsc = 0;

static int g_frame_mapped = -1; /* 1 host-visible frames (copy-in), 0 device-local (A/B), -1 not yet seen */
static uint64_t g_flips = 0, g_generated = 0, g_submitted = 0, g_submit_ok = 0;
static int64_t g_last_rc = 0;
static int64_t g_last_submit_rc = 0;
static uint64_t g_copyin_ns = 0, g_gpu_ns = 0, g_copyout_ns = 0;
static uint64_t g_ping_ns = 0, g_present_ns = 0; /* timing build: the queue ping and the present copy */
static VkCommandBuffer g_cmd2 = VK_NULL_HANDLE;     /* the present copy's own command buffer */
static VkCommandBuffer g_cmd_ping = VK_NULL_HANDLE; /* an empty one, recorded once: the queue ping */
static uint64_t g_total_min = ~0ull, g_total_max = 0;
static uint64_t g_total_acc = 0;

static inline uint64_t tsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}
#define TSC_NS(a, b) (((b) - (a)) * 1000ull / 1596ull) /* 1.5963 GHz TSC -> ns, /1000 scaled */

/* the eboot's .got is RELRO (read-only) at runtime - the loader payload writes it via
 * kernel_proc_copyin, but user code must lift the page first (the rtld did the same). */
static bool write_setflip_got(uint64_t value)
{
    const uint64_t page = SETFLIP_GOT_ADDR & ~0x3fffull; /* 16 KiB PS5 page */
    if (mprotect((void *)(uintptr_t)page, 0x4000, 0x3 /* PROT_READ|PROT_WRITE */) != 0)
        return false;
    *(volatile uint64_t *)SETFLIP_GOT_ADDR = value;
    mprotect((void *)(uintptr_t)page, 0x4000, 0x1 /* PROT_READ: RELRO back */);
    return true;
}

static void label_counters_append(void); /* defined in loop_label.inc */
static void write_counters(const char *why)
{
    /* the loop's wall time so far (or in total once stopped): game and generated rates */
    const uint64_t end_tsc = g_loop_end_tsc ? g_loop_end_tsc : tsc();
    const uint64_t elapsed_ns = g_loop_start_tsc ? TSC_NS(g_loop_start_tsc, end_tsc) : 0;
    const double elapsed_s = (double)elapsed_ns / 1e9;
    char buf[768];
    int n = snprintf(buf, sizeof(buf),
                     "flips=%llu gen=%llu sub=%llu ok=%llu lastrc=%ld submit_rc=%ld queue=%llu "
                     "copyin_us=%llu gpu_us=%llu copyout_us=%llu ping_us=%llu present_us=%llu total_us min=%llu "
                     "max=%llu avg=%.1f frames=%s hook=%llu skipped=%llu worker=%d present=%d | "
                     "elapsed_ms=%llu game_fps=%.1f gen_fps=%.1f limited=%llu limit_wait_ms=%llu "
                     "rate_rc=%d rate_calls=%llu restore_rc=%d %s\n",
                     (unsigned long long)g_flips, (unsigned long long)g_generated, (unsigned long long)g_submitted,
                     (unsigned long long)g_submit_ok, (long)g_last_rc, (long)g_last_submit_rc,
                     (unsigned long long)(uintptr_t)g_queue, (unsigned long long)(g_copyin_ns / 1000),
                     (unsigned long long)(g_gpu_ns / 1000), (unsigned long long)(g_copyout_ns / 1000),
                     (unsigned long long)(g_ping_ns / 1000), (unsigned long long)(g_present_ns / 1000),
                     (unsigned long long)(g_total_min / 1000), (unsigned long long)(g_total_max / 1000),
                     g_flips ? (double)(g_total_acc / 1000) / (double)g_flips : 0.0,
                     g_frame_mapped < 0 ? "unseen" : (g_frame_mapped ? "host-visible" : "device-local"),
                     (unsigned long long)g_hook_calls, (unsigned long long)g_skipped, g_worker_rc, g_present_state,
                     (unsigned long long)(elapsed_ns / 1000000ull), elapsed_s > 0.0 ? (double)g_hook_calls / elapsed_s : 0.0,
                     elapsed_s > 0.0 ? (double)g_submit_ok / elapsed_s : 0.0, (unsigned long long)g_limited,
                     (unsigned long long)(g_limit_wait_ns / 1000000ull), (int)g_rate_rc,
                     (unsigned long long)g_rate_calls, (int)g_rate_restore_rc, why);
    int fd = open("/data/gta6-lsfg-run.txt", O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd >= 0)
    {
        if (n > 0)
            (void)!write(fd, buf, (size_t)n);
        close(fd);
    }
    label_counters_append(); /* the label loop's own counters, a second line (loop_label.inc) */
}

static void stop_loop(const char *why)
{
    g_fatal = true; /* stop_loop is the error path; the toggle's pause is fg_pause (loop_label.inc) */
    if (g_stopped)
        return;
    g_stopped = true; /* the hook's limiter stops at once: the game paces itself again */
    g_loop_end_tsc = tsc();
    /* the game's own lock back on the handle (30 Hz at 60, 40 at 120: g_game_flip_rate) */
    if (g_handle >= 0)
        g_rate_restore_rc = sceVideoOutSetFlipRate((int32_t)g_handle, g_game_flip_rate);
    /* NOTE: no GOT restore. The RELRO lift worked once (install) but the second store
     * faulted (run 191246) - and the hook forwards flips harmlessly once stopped, so the
     * game keeps running with it installed. The GOT stays pointing at flip_hook forever. */
    write_counters(why);
}

static void flog(const char *path, const char *fmt, ...); /* defined with the probes below */

/* one command buffer, submitted alone and waited for (ps5vk's submission is synchronous) */
static bool submit_wait(VkCommandBuffer cmd, const char *what)
{
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    const VkResult r = vkQueueSubmit(g_queue, 1, &si, VK_NULL_HANDLE);
    char why[80];
    if (r != VK_SUCCESS)
    {
        g_last_submit_rc = (int64_t)r;
        snprintf(why, sizeof(why), "vkQueueSubmit failed (%s)", what);
        stop_loop(why);
        return false;
    }
    if (vkQueueWaitIdle(g_queue) != VK_SUCCESS)
    {
        snprintf(why, sizeof(why), "vkQueueWaitIdle failed (%s)", what);
        stop_loop(why);
        return false;
    }
    return true;
}

/* M3d label + present thread: do_frame, flip_hook and frame_worker (the worker build before it
 * is in git history / /tmp/lsfg_test.cpp.pre-label). setup.sh writes g6_build_config.h
 * (G6_ZEROCOPY 0: the display-paced copying loop, loop_label_paced.inc = item 15's 15-minute
 * build; 1: the zero-copy loop, loop_label.inc + do_frame_zc.inc) and stages the matching loop
 * as /tmp/loop_label.inc. */
#include "g6_build_config.h"
#include "loop_label.inc"

/* LSFG's optical-flow scale (the motion passes' resolution; the generated frame is always 4K). 40->120 runs
 * those passes twice per frame, and at full 4K flow the game + LSFG did not fit 25 ms of GPU (run
 * fg120-run1: game 26.9 fps): the 120 build defaults to 0.5 (a quarter of the flow work). On the console,
 * /data/gta6-fg-flow100 or -flow75 (a file or a directory) overrides it - read once, at bring-up, so a
 * change needs a relaunch. The 30->60 build keeps 1.0, the proven setting. */
#ifndef G6_FLOW_SCALE
#if G6_MULTIGEN
#define G6_FLOW_SCALE 0.5f
#else
#define G6_FLOW_SCALE 1.0f
#endif
#endif
static float flow_scale_wanted(void)
{
#if G6_MULTIGEN
    struct stat st;
    if (stat("/data/gta6-fg-flow100", &st) == 0)
        return 1.0f;
    if (stat("/data/gta6-fg-flow75", &st) == 0)
        return 0.75f;
#endif
    return G6_FLOW_SCALE;
}

/* the minimal compute probe (ps5vk's probes/c0/dispatch.spv): one trivial pipeline through
 * the full in-process path. If its dispatch completes, compute works in the game's AGC
 * context and the LSFG hang is in the shaders' resources; if it hangs too, compute
 * dispatch itself is contextually blocked. Result -> /data/gta6-probe.txt.
 * Returns true only when the shader's word was read back. */
static bool run_compute_probe(VkDevice device, VmaAllocator allocator, uint32_t qf)
{
    char msg[160];
    int n;
    int fd = open("/data/gta6-probe.txt", O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd < 0)
        return false;
    n = snprintf(msg, sizeof(msg), "probe start\n");
    (void)!write(fd, msg, (size_t)n);

    VkShaderModule module = VK_NULL_HANDLE;
    {
        VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smi.codeSize = g_probe_spv_words * 4;
        smi.pCode = g_probe_spv;
        VkResult r = vkCreateShaderModule(device, &smi, nullptr, &module);
        n = snprintf(msg, sizeof(msg), "shader module: %d\n", (int)r);
        (void)!write(fd, msg, (size_t)n);
        if (r != VK_SUCCESS)
        {
            close(fd);
            return false;
        }
    }
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    {
        VkDescriptorSetLayoutBinding b = {};
        b.binding = 0;
        b.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        b.descriptorCount = 1;
        b.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        VkDescriptorSetLayoutCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        ci.bindingCount = 1;
        ci.pBindings = &b;
        VkResult r = vkCreateDescriptorSetLayout(device, &ci, nullptr, &layout);
        n = snprintf(msg, sizeof(msg), "set layout: %d\n", (int)r);
        (void)!write(fd, msg, (size_t)n);
        if (r != VK_SUCCESS)
        {
            close(fd);
            return false;
        }
    }
    VkPipelineLayout playout = VK_NULL_HANDLE;
    {
        VkPipelineLayoutCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        ci.setLayoutCount = 1;
        ci.pSetLayouts = &layout;
        VkResult r = vkCreatePipelineLayout(device, &ci, nullptr, &playout);
        n = snprintf(msg, sizeof(msg), "pipeline layout: %d\n", (int)r);
        (void)!write(fd, msg, (size_t)n);
        if (r != VK_SUCCESS)
        {
            close(fd);
            return false;
        }
    }
    VkPipeline pipeline = VK_NULL_HANDLE;
    {
        VkComputePipelineCreateInfo ci = {};
        ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = module;
        ci.stage.pName = "main";
        ci.layout = playout;
        VkResult r = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipeline);
        n = snprintf(msg, sizeof(msg), "pipeline: %d\n", (int)r);
        (void)!write(fd, msg, (size_t)n);
        if (r != VK_SUCCESS)
        {
            close(fd);
            return false;
        }
    }
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    void *mapped = nullptr;
    {
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = 4096;
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        VmaAllocationCreateInfo aci = {};
        aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo info = {};
        VkResult r = vmaCreateBuffer(allocator, &bci, &aci, &buffer, &alloc, &info);
        mapped = info.pMappedData;
        n = snprintf(msg, sizeof(msg), "buffer: %d mapped=%p\n", (int)r, mapped);
        (void)!write(fd, msg, (size_t)n);
        if (r != VK_SUCCESS || !mapped)
        {
            close(fd);
            return false;
        }
    }
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    {
        VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
        VkDescriptorPoolCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = 1;
        ci.poolSizeCount = 1;
        ci.pPoolSizes = &ps;
        VkResult r = vkCreateDescriptorPool(device, &ci, nullptr, &pool);
        if (r != VK_SUCCESS)
        {
            n = snprintf(msg, sizeof(msg), "pool: %d\n", (int)r);
            (void)!write(fd, msg, (size_t)n);
            close(fd);
            return false;
        }
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &layout;
        r = vkAllocateDescriptorSets(device, &ai, &set);
        n = snprintf(msg, sizeof(msg), "set: %d\n", (int)r);
        (void)!write(fd, msg, (size_t)n);
        if (r != VK_SUCCESS)
        {
            close(fd);
            return false;
        }
        VkDescriptorBufferInfo dbi = {buffer, 0, 4096};
        VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = set;
        w.dstBinding = 0;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo = &dbi;
        vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
    }
    VkQueue queue = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    {
        vkGetDeviceQueue(device, qf, 0, &queue);
        VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        VkCommandPool cpool = VK_NULL_HANDLE;
        VkResult r = vkCreateCommandPool(device, &pci, nullptr, &cpool);
        if (r != VK_SUCCESS || !queue)
        {
            n = snprintf(msg, sizeof(msg), "pool/queue: %d queue=%p\n", (int)r, (void *)queue);
            (void)!write(fd, msg, (size_t)n);
            close(fd);
            return false;
        }
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = cpool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        r = vkAllocateCommandBuffers(device, &ai, &cmd);
        n = snprintf(msg, sizeof(msg), "queue=%p cmd: %d\n", (void *)queue, (int)r);
        (void)!write(fd, msg, (size_t)n);
        if (r != VK_SUCCESS)
        {
            close(fd);
            return false;
        }
    }
    memset(mapped, 0, 4096);
    ps5vk_flush_cpu_cache(mapped, 4096);
    {
        VkResult r = vkResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        if (r == VK_SUCCESS)
            r = vkBeginCommandBuffer(cmd, &bi);
        if (r == VK_SUCCESS)
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        if (r == VK_SUCCESS)
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, playout, 0, 1, &set, 0, nullptr);
        if (r == VK_SUCCESS)
            vkCmdDispatch(cmd, 4, 4, 4);
        if (r == VK_SUCCESS)
            r = vkEndCommandBuffer(cmd);
        n = snprintf(msg, sizeof(msg), "record: %d\n", (int)r);
        (void)!write(fd, msg, (size_t)n);
        if (r != VK_SUCCESS)
        {
            close(fd);
            return false;
        }
        const uint64_t t0 = tsc();
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        r = vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
        if (r == VK_SUCCESS)
            r = vkQueueWaitIdle(queue);
        const uint64_t t1 = tsc();
        n = snprintf(msg, sizeof(msg), "submit+wait: %d (%llu us)\n", (int)r,
                     (unsigned long long)((t1 - t0) / 1596));
        (void)!write(fd, msg, (size_t)n);
        if (r != VK_SUCCESS)
        {
            close(fd);
            return false;
        }
    }
    ps5vk_flush_cpu_cache(mapped, 4096);
    {
        uint32_t hits = 0;
        for (uint32_t i = 0; i < 1024; i++)
            if (((const volatile uint32_t *)mapped)[i] == 0xa5a5a5a5u)
                hits++;
        n = snprintf(msg, sizeof(msg), "READBACK: %u of 1024 dwords are 0xa5a5a5a5 -> %s\n", hits,
                     hits > 0 ? "COMPUTE WORKS IN THE GAME" : "no write (shader did not run)");
        (void)!write(fd, msg, (size_t)n);
        close(fd);
        return hits > 0;
    }
}

/* fd-level line logger: append one formatted line (open/write/close, so a crash keeps it) */
#include <cstdarg>
static void flog(const char *path, const char *fmt, ...)
{
    char msg[1024]; /* 320 cut the multi loop's 3-line counters (2026-11-28) */
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (n <= 0)
        return;
    if (n >= (int)sizeof(msg))
        n = (int)sizeof(msg) - 1;
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0777);
    if (fd >= 0)
    {
        (void)!write(fd, msg, (size_t)n);
        close(fd);
    }
}

static void ftrunc(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd >= 0)
        close(fd);
}

/* ===================== the image probe (HANDOFF late night: the next bisect step) =====
 * The ps5vk repo's probes/c0-images/dispatch.spv through the exact Vulkan recipe of the repo's
 * d2-compute-images case (driver/tests/ps5vk_compute.c with .images = true), which ran on this
 * Pro: two 64x4 R8G8B8A8 OPTIMAL images, a nearest clamp-to-edge sampler, set 0 = combined
 * image sampler, set 1 = storage image, a buffer->image upload, one dispatch of 1x4x1 groups
 * (64x1x1 threads), an image->buffer readback, and all 256 texels checked against the
 * shader's .bgra swizzle. Completes -> image descriptors work in the game's context; fails ->
 * the image path is what the game rejects. Every step -> /data/gta6-probe-img.txt */
#include "dispatch_img_spv.h"

#define IMG_LOG "/data/gta6-probe-img.txt"
enum { IMG_OK = 0, IMG_MISMATCH = 1, IMG_FAILED = 2 };
#define IMG_STEP(name, expr)                                                                       \
    do                                                                                             \
    {                                                                                              \
        const VkResult r_ = (expr);                                                                \
        flog(IMG_LOG, "%s: %d\n", (name), (int)r_);                                                \
        if (r_ != VK_SUCCESS)                                                                      \
            return IMG_FAILED;                                                                     \
    } while (0)

static int run_image_probe(VkPhysicalDevice pd, VkDevice device, uint32_t qf)
{
    ftrunc(IMG_LOG);
    flog(IMG_LOG, "image probe start (c0-images, the d2-compute-images recipe)\n");

    VkShaderModule module = VK_NULL_HANDLE;
    {
        VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smi.codeSize = g_probe_img_spv_words * 4;
        smi.pCode = g_probe_img_spv;
        IMG_STEP("shader module", vkCreateShaderModule(device, &smi, nullptr, &module));
    }
    VkDescriptorSetLayout set_layout[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    for (uint32_t i = 0; i < 2; i++)
    {
        VkDescriptorSetLayoutBinding b = {};
        b.binding = 0;
        b.descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        b.descriptorCount = 1;
        b.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        VkDescriptorSetLayoutCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        ci.bindingCount = 1;
        ci.pBindings = &b;
        IMG_STEP(i == 0 ? "set layout 0 (combined image sampler)" : "set layout 1 (storage image)",
                 vkCreateDescriptorSetLayout(device, &ci, nullptr, &set_layout[i]));
    }
    VkPipelineLayout playout = VK_NULL_HANDLE;
    {
        VkPipelineLayoutCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        ci.setLayoutCount = 2;
        ci.pSetLayouts = set_layout;
        IMG_STEP("pipeline layout", vkCreatePipelineLayout(device, &ci, nullptr, &playout));
    }
    VkPipeline pipeline = VK_NULL_HANDLE;
    {
        VkComputePipelineCreateInfo ci = {};
        ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = module;
        ci.stage.pName = "main";
        ci.layout = playout;
        IMG_STEP("pipeline", vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipeline));
    }

    VkPhysicalDeviceMemoryProperties mp = {};
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);

    /* the host-visible coherent buffer: the upload source (offset 0) and the readback (offset 1024) */
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory buffer_memory = VK_NULL_HANDLE;
    void *mapped = nullptr;
    {
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = 4096;
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                    VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        IMG_STEP("buffer", vkCreateBuffer(device, &bci, nullptr, &buffer));
        VkMemoryRequirements req = {};
        vkGetBufferMemoryRequirements(device, buffer, &req);
        const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        uint32_t type = UINT32_MAX;
        for (uint32_t i = 0; i < mp.memoryTypeCount && type == UINT32_MAX; i++)
            if ((req.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want)
                type = i;
        flog(IMG_LOG, "memory types %u, buffer type %u (flags 0x%x)\n", mp.memoryTypeCount, type,
             type == UINT32_MAX ? 0u : (unsigned)mp.memoryTypes[type].propertyFlags);
        if (type == UINT32_MAX)
            return IMG_FAILED;
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = type;
        IMG_STEP("buffer memory", vkAllocateMemory(device, &mai, nullptr, &buffer_memory));
        IMG_STEP("bind buffer", vkBindBufferMemory(device, buffer, buffer_memory, 0));
        IMG_STEP("map buffer", vkMapMemory(device, buffer_memory, 0, VK_WHOLE_SIZE, 0, &mapped));
        flog(IMG_LOG, "buffer mapped at %p\n", mapped);
        if (!mapped)
            return IMG_FAILED;
    }
    /* 64x4 RGBA texels, the harness's pattern */
    uint8_t *const px = (uint8_t *)mapped;
    memset(px, 0, 4096);
    for (uint32_t y = 0; y < 4; y++)
        for (uint32_t x = 0; x < 64; x++)
        {
            const uint32_t at = (y * 64 + x) * 4;
            px[at] = (uint8_t)(x * 3);
            px[at + 1] = (uint8_t)(y * 61 + 7);
            px[at + 2] = (uint8_t)(255 - x * 2);
            px[at + 3] = 255;
        }
    ps5vk_flush_cpu_cache(px, 4096);

    VkImage images[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkDeviceMemory image_memory[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkImageView views[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    for (uint32_t i = 0; i < 2; i++)
    {
        VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = VK_FORMAT_R8G8B8A8_UNORM;
        ii.extent = {64, 4, 1};
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = i == 0 ? (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)
                          : (VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        IMG_STEP(i == 0 ? "image 0 (sampled source)" : "image 1 (storage destination)",
                 vkCreateImage(device, &ii, nullptr, &images[i]));
        VkMemoryRequirements req = {};
        vkGetImageMemoryRequirements(device, images[i], &req);
        uint32_t type = 0;
        while (type < mp.memoryTypeCount && !(req.memoryTypeBits & (1u << type)))
            type++;
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = type;
        flog(IMG_LOG, "image %u: %llu bytes, alignment %llu, memory type %u\n", i,
             (unsigned long long)req.size, (unsigned long long)req.alignment, type);
        IMG_STEP("image memory", vkAllocateMemory(device, &mai, nullptr, &image_memory[i]));
        IMG_STEP("bind image", vkBindImageMemory(device, images[i], image_memory[i], 0));
        VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = images[i];
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = VK_FORMAT_R8G8B8A8_UNORM;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        IMG_STEP("image view", vkCreateImageView(device, &vi, nullptr, &views[i]));
    }
    VkSampler sampler = VK_NULL_HANDLE;
    {
        VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = VK_FILTER_NEAREST;
        si.minFilter = VK_FILTER_NEAREST;
        si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        IMG_STEP("sampler", vkCreateSampler(device, &si, nullptr, &sampler));
    }
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet sets[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    {
        const VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1},
                                            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}};
        VkDescriptorPoolCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = 2;
        ci.poolSizeCount = 2;
        ci.pPoolSizes = ps;
        IMG_STEP("descriptor pool", vkCreateDescriptorPool(device, &ci, nullptr, &pool));
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = pool;
        ai.descriptorSetCount = 2;
        ai.pSetLayouts = set_layout;
        IMG_STEP("descriptor sets", vkAllocateDescriptorSets(device, &ai, sets));
        for (uint32_t i = 0; i < 2; i++)
        {
            VkDescriptorImageInfo dii = {};
            dii.sampler = i == 0 ? sampler : VK_NULL_HANDLE;
            dii.imageView = views[i];
            dii.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = sets[i];
            w.dstBinding = 0;
            w.descriptorCount = 1;
            w.descriptorType = ps[i].type;
            w.pImageInfo = &dii;
            vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
        }
    }
    VkQueue queue = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    {
        vkGetDeviceQueue(device, qf, 0, &queue);
        VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.queueFamilyIndex = qf;
        VkCommandPool cpool = VK_NULL_HANDLE;
        IMG_STEP("command pool", vkCreateCommandPool(device, &pci, nullptr, &cpool));
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = cpool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        IMG_STEP("command buffer", vkAllocateCommandBuffers(device, &ai, &cmd));
        if (!queue)
            return IMG_FAILED;
    }
    {
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        IMG_STEP("begin", vkBeginCommandBuffer(cmd, &bi));
        VkMemoryBarrier host = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        host.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
        host.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &host, 0,
                             nullptr, 0, nullptr);
        VkImageMemoryBarrier ib[2] = {};
        for (uint32_t i = 0; i < 2; i++)
        {
            ib[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            ib[i].dstAccessMask = i == 0 ? VK_ACCESS_TRANSFER_WRITE_BIT : VK_ACCESS_SHADER_WRITE_BIT;
            ib[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            ib[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
            ib[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib[i].image = images[i];
            ib[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        }
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0,
                             nullptr, 2, ib);
        VkBufferImageCopy copy = {};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {64, 4, 1};
        copy.bufferOffset = 0;
        vkCmdCopyBufferToImage(cmd, buffer, images[0], VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        ib[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        ib[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        ib[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr,
                             0, nullptr, 1, ib);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, playout, 0, 2, sets, 0, nullptr);
        vkCmdDispatch(cmd, 1, 4, 1);
        VkMemoryBarrier rb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        rb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        rb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &rb, 0,
                             nullptr, 0, nullptr);
        copy.bufferOffset = 1024;
        vkCmdCopyImageToBuffer(cmd, images[1], VK_IMAGE_LAYOUT_GENERAL, buffer, 1, &copy);
        VkMemoryBarrier hb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        hb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hb, 0, nullptr, 0,
                             nullptr);
        IMG_STEP("record (end)", vkEndCommandBuffer(cmd));
    }
    {
        VkFence fence = VK_NULL_HANDLE;
        VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        IMG_STEP("fence", vkCreateFence(device, &fci, nullptr, &fence));
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        const uint64_t t0 = tsc();
        const VkResult sr = vkQueueSubmit(queue, 1, &si, fence);
        const VkResult wr = sr == VK_SUCCESS ? vkWaitForFences(device, 1, &fence, VK_TRUE, 5000000000ull) : sr;
        const uint64_t t1 = tsc();
        flog(IMG_LOG, "submit %d, wait %d (%llu us)\n", (int)sr, (int)wr, (unsigned long long)(TSC_NS(t0, t1) / 1000));
        if (sr != VK_SUCCESS || wr != VK_SUCCESS)
        {
            flog(IMG_LOG, "IMAGE PROBE DID NOT COMPLETE -> the image path is what the game's context rejects "
                          "(see /data/gta6-hang.txt for this submission)\n");
            return IMG_FAILED;
        }
    }
    ps5vk_flush_cpu_cache(px, 4096);
    uint32_t matched = 0;
    for (uint32_t at = 0; at < 1024; at += 4)
    {
        const uint8_t expected[4] = {px[at + 2], px[at + 1], px[at], px[at + 3]};
        if (memcmp(px + 1024 + at, expected, 4) == 0)
            matched++;
    }
    const uint32_t *const w = (const uint32_t *)px;
    flog(IMG_LOG, "texel 0 in %08x out %08x, texel 255 in %08x out %08x\n", w[0], w[256], w[255], w[511]);
    flog(IMG_LOG, "READBACK: %u of 256 texels match the shader's .bgra -> %s\n", matched,
         matched == 256 ? "IMAGE DESCRIPTORS WORK IN THE GAME"
                        : "the dispatch completed but the image result is wrong");
    return matched == 256 ? IMG_OK : IMG_MISMATCH;
}

/* ===================== raw golden dispatches: the hung LSFG dispatch's SHAPE =====
 * The hang dump's first dispatch (the mipmaps pass) is 32x32 threads (32 wave32 waves) in CU
 * mode (COMPUTE_PGM_RSRC1 0x402c0003: WGP_MODE clear) with 4 KiB of LDS - every wave slot of
 * one CU at once. The proven probes launch 1- and 64-thread groups. In a homebrew a CU is
 * always free; inside a game that keeps every CU busy, such a group may never find one, which
 * would hang the dispatch while the game itself keeps running.
 * Test: the ps5vk repo's golden c0 stage (golden_c0.h, byte-identical, fnv1a64-checked) in our
 * own in-window direct memory, its address words relocated, submitted with
 * sceAgcDriverSubmitDcb (no ps5vk involved) - first exactly, then with the LSFG shapes
 * (the golden ISA has every thread store the same word, so any shape is harmless).
 * Stops at the first one that does not complete. -> /data/gta6-golden.txt */
#include "golden_c0.h"

#define GOLD_LOG "/data/gta6-golden.txt"
extern "C" int32_t sceAgcDriverSubmitDcb(void *description);
extern "C" int32_t sceAgcSuspendPoint(void);
extern "C" int64_t sceKernelGetDirectMemorySize(void);
extern "C" int32_t sceKernelAllocateDirectMemory(int64_t, int64_t, size_t, size_t, int, int64_t *);
extern "C" int32_t sceKernelMapDirectMemory(void **, size_t, int, int, int64_t, size_t);

/* ps5vk_private.h's struct ps5vk_agc_submit_description */
struct agc_submit_description
{
    void *words;
    uint32_t word_count;
    uint8_t flag;
    uint8_t padding[3];
};

struct golden_shape
{
    const char *name;
    uint32_t tx, ty, tz, rsrc1, rsrc2, gx, gy, gz;
};

enum { G_OK = 0, G_REFUSED = 1, G_HUNG = 2, G_SKIP = 3 };

static uint64_t fnv1a64(const uint8_t *p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++)
    {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

static int golden_run(const char *name, const golden_shape *shape, uint32_t value, bool control)
{
    const size_t bytes = k_golden_stage_bytes;
    int64_t phys = -1;
    void *addr = nullptr;
    const int32_t arc = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), bytes, bytes, 12, &phys);
    const int32_t mrc = arc == 0 ? sceKernelMapDirectMemory(&addr, bytes, 0x33, 0, phys, bytes) : -1;
    if (arc != 0 || mrc != 0 || !addr)
    {
        flog(GOLD_LOG, "%s: stage allocation rc 0x%08x map rc 0x%08x -> skipped\n", name, (unsigned)arc, (unsigned)mrc);
        return G_SKIP;
    }
    uint8_t *const s = (uint8_t *)addr;
    const uint64_t S = (uint64_t)(uintptr_t)s;
    /* the golden ISA hardcodes the table pointer's high word (s_mov_b32 s3, 2) */
    if ((S >> 32) != 2 || (S & 0xffffffffull) > 0x100000000ull - bytes)
    {
        flog(GOLD_LOG, "%s: stage %#llx is outside the 0x2_xxxxxxxx window -> skipped\n", name, (unsigned long long)S);
        return G_SKIP;
    }
    memset(s, 0, bytes);
    for (uint32_t c = 0; c < k_golden_chunk_count; c++)
        memcpy(s + k_golden_chunks[c].offset, k_golden_chunks[c].words, sizeof(k_golden_chunks[c].words));
    const bool same = fnv1a64(s, bytes) == k_golden_fnv1a64;

    uint32_t w[k_golden_cmd_words];
    memcpy(w, k_golden_cmd, sizeof(w));
    w[12] = (uint32_t)((S + 0xc000) >> 8);  /* COMPUTE_PGM_LO */
    w[13] = (uint32_t)((S + 0xc000) >> 40); /* COMPUTE_PGM_HI */
    w[28] = (uint32_t)(S + 0xd000);         /* USER_DATA_2: the table pointer's low word */
    w[53] = (uint32_t)(S + 0xfffc);         /* RELEASE_MEM address */
    w[54] = (uint32_t)((S + 0xfffc) >> 32);
    w[55] = value; /* RELEASE_MEM data */
    if (shape)
    {
        w[7] = shape->tx;
        w[8] = shape->ty;
        w[9] = shape->tz;
        w[16] = shape->rsrc1;
        w[17] = shape->rsrc2;
        w[44] = shape->gx;
        w[45] = shape->gy;
        w[46] = shape->gz;
    }
    uint32_t *const cmd = (uint32_t *)(s + k_golden_cmd_offset);
    memset(cmd, 0, 0x100);
    const uint32_t nwords = control ? 8u : k_golden_cmd_words;
    memcpy(cmd, control ? w + 50 : w, nwords * sizeof(uint32_t));
    uint32_t *const tbl = (uint32_t *)(s + 0xd000); /* the storage buffer descriptor -> stage+0xe000 */
    tbl[0] = (uint32_t)(S + 0xe000);
    tbl[1] = (tbl[1] & 0xffff0000u) | (uint32_t)(((S + 0xe000) >> 32) & 0xffffu);
    volatile uint32_t *const marker = (volatile uint32_t *)(s + 0xfffc);
    volatile uint32_t *const word = (volatile uint32_t *)(s + 0xe000);
    ps5vk_flush_cpu_cache(s, bytes);
    flog(GOLD_LOG, "%s: stage %#llx (golden bytes %s), %u words, threads %ux%ux%u groups %ux%ux%u rsrc1 %08x rsrc2 %08x\n",
         name, (unsigned long long)S, same ? "identical" : "MISMATCH", nwords, w[7], w[8], w[9], w[44], w[45], w[46],
         w[16], w[17]);

    agc_submit_description d = {cmd, nwords, 0, {0, 0, 0}};
    const uint64_t t0 = tsc();
    const int32_t rc = sceAgcDriverSubmitDcb(&d);
    if (rc != 0)
    {
        flog(GOLD_LOG, "%s: sceAgcDriverSubmitDcb refused: 0x%08x\n", name, (unsigned)rc);
        return G_REFUSED;
    }
    const int32_t src = sceAgcSuspendPoint();
    bool done = false;
    uint64_t t1 = t0;
    for (uint32_t spin = 0;; spin++)
    {
        ps5vk_flush_cpu_cache((const void *)marker, 4);
        t1 = tsc();
        if (*marker == value)
        {
            done = true;
            break;
        }
        if (TSC_NS(t0, t1) > 3000000000ull)
            break;
        if (spin < 4000)
            __asm__ volatile("pause");
        else
            usleep(100);
    }
    ps5vk_flush_cpu_cache((const void *)word, 4);
    const uint32_t got = *word;
    const char *verdict = done ? (control ? "COMPLETED"
                                          : (got == 0xa5a5a5a5u ? "COMPLETED, the shader ran"
                                                                : "COMPLETED but the shader word is missing"))
                               : (got == 0xa5a5a5a5u ? "HUNG after the shader ran (end-of-pipe never signalled)"
                                                     : "HUNG: the dispatch never ran within 3 s");
    flog(GOLD_LOG, "%s: suspend 0x%08x, marker %08x after %llu us, shader word %08x -> %s\n", name, (unsigned)src,
         *marker, (unsigned long long)(TSC_NS(t0, t1) / 1000), got, verdict);
    return done ? G_OK : G_HUNG;
}

static const golden_shape k_golden_shapes[] = {
    {"S1 8x8 threads, 240x135 groups, WGP mode (most LSFG passes)", 8, 8, 1, 0x602c0003u, 0x00000986u, 240, 135, 1},
    {"S2 32x32 threads, 60x34 groups, WGP mode", 32, 32, 1, 0x602c0003u, 0x00000986u, 60, 34, 1},
    {"S3 32x32 threads, 60x34 groups, CU mode + 4 KiB LDS (the hung step's first dispatch)", 32, 32, 1, 0x402c0003u,
     0x00040986u, 60, 34, 1},
};

static int golden_phase(void)
{
    int r = golden_run("E0 control (RELEASE_MEM only)", nullptr, 0x4239c0c0u, true);
    if (r != G_OK)
        return r;
    r = golden_run("E1 golden c0 dispatch (exact stream)", nullptr, 0x42390001u, false);
    if (r != G_OK)
        return r;
    for (uint32_t i = 0; i < sizeof(k_golden_shapes) / sizeof(k_golden_shapes[0]); i++)
    {
        r = golden_run(k_golden_shapes[i].name, &k_golden_shapes[i], 0x42390002u + i, false);
        if (r != G_OK)
            return r;
    }
    flog(GOLD_LOG, "all raw dispatches completed: the LSFG shape is not what hangs\n");
    return G_OK;
}

/* ===================== the mipmaps mini-replica: bisect by ingredient =====================
 * The hung step is the LSFG mipmaps pass on its own (runs 220429/221110). Its table binds a
 * UBO, a border sampler, the 4K frame image (tiled 64KB_R_X), a nearest sampler and five
 * linear R32F storage images; it runs 32x32 groups with 4 KiB of LDS. Each replica below adds
 * one of those ingredients to a compiled shader of the same shape (replica/*.comp), dispatched
 * 60x34x1 like the real pass, with images allocated through VMA as LSFG's are. Stops at the
 * first that does not complete; the split driver's hang dump then shows its packets + table.
 * -> /data/gta6-replica.txt */
#include "replica_spv.h"

#define REP_LOG "/data/gta6-replica.txt"
enum { REP_OK = 0, REP_SETUP = 1, REP_HUNG = 2 };

struct replica_cfg
{
    const char *name;
    bool shader_b;       /* false: replica A (2 rgba8 outputs); true: replica B (UBO + 5 R32F mips) */
    bool tiled_source;   /* the source gets the LSFG frame image's usage (COLOR_ATTACHMENT -> tiled) */
    bool border_sampler; /* LSFG's border sampler instead of nearest clamp-to-edge */
};

/* this replica's images, freed once it has completed (a hung one keeps everything: the GPU
 * may still reach it) so the window has room for the next replica and for LSFG */
struct rep_alloc
{
    VkImage image;
    VmaAllocation alloc;
};
static rep_alloc rep_allocs[8];
static uint32_t rep_allocs_n = 0;
static VkImageView rep_views[8];
static uint32_t rep_views_n = 0;

static void rep_free(VkDevice device, VmaAllocator allocator)
{
    for (uint32_t i = 0; i < rep_views_n; i++)
        vkDestroyImageView(device, rep_views[i], nullptr);
    for (uint32_t i = 0; i < rep_allocs_n; i++)
        vmaDestroyImage(allocator, rep_allocs[i].image, rep_allocs[i].alloc);
    rep_views_n = 0;
    rep_allocs_n = 0;
}

static bool rep_image(VkDevice device, VmaAllocator allocator, uint32_t w, uint32_t h, VkFormat format,
                      VkImageUsageFlags usage, VkImage *image, VkImageView *view, const char *what)
{
    VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = format;
    ii.extent = {w, h, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_GPU_ONLY;
    VmaAllocation alloc = VK_NULL_HANDLE;
    VkResult r = vmaCreateImage(allocator, &ii, &aci, image, &alloc, nullptr);
    bool dedicated = false;
    if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY)
    {
        /* the 4 GiB window has no room for a new VMA block: ask for exactly this image */
        aci.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        r = vmaCreateImage(allocator, &ii, &aci, image, &alloc, nullptr);
        dedicated = true;
    }
    VkMemoryRequirements req = {};
    if (r == VK_SUCCESS)
        vkGetImageMemoryRequirements(device, *image, &req);
    flog(REP_LOG, "  %s %ux%u format %d usage 0x%x: %d (%llu bytes, alignment %llu%s)\n", what, w, h, (int)format,
         (unsigned)usage, (int)r, (unsigned long long)req.size, (unsigned long long)req.alignment,
         dedicated ? ", dedicated after a block OOM" : "");
    if (r != VK_SUCCESS)
        return false;
    if (rep_allocs_n < 8)
        rep_allocs[rep_allocs_n++] = {*image, alloc};
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = *image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    r = vkCreateImageView(device, &vi, nullptr, view);
    if (r != VK_SUCCESS)
        flog(REP_LOG, "  %s view: %d\n", what, (int)r);
    else if (rep_views_n < 8)
        rep_views[rep_views_n++] = *view;
    return r == VK_SUCCESS;
}

#define REP_STEP(name, expr)                                                                       \
    do                                                                                             \
    {                                                                                              \
        const VkResult r_ = (expr);                                                                \
        if (r_ != VK_SUCCESS)                                                                      \
        {                                                                                          \
            flog(REP_LOG, "  %s: %d -> not run\n", (name), (int)r_);                                \
            return REP_SETUP;                                                                      \
        }                                                                                          \
    } while (0)

static int run_replica(VkDevice device, VmaAllocator allocator, uint32_t qf, const replica_cfg &cfg)
{
    rep_free(device, allocator); /* what a replica whose setup failed left behind */
    flog(REP_LOG, "%s\n", cfg.name);
    VkShaderModule module = VK_NULL_HANDLE;
    {
        VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smi.codeSize = (cfg.shader_b ? g_replica_b_spv_words : g_replica_a_spv_words) * 4;
        smi.pCode = cfg.shader_b ? g_replica_b_spv : g_replica_a_spv;
        REP_STEP("shader module", vkCreateShaderModule(device, &smi, nullptr, &module));
    }
    /* bindings: A = sampler+image, 2 storage; B = UBO, sampler+image, 5 storage */
    const uint32_t outputs = cfg.shader_b ? 5u : 2u;
    const uint32_t first_output = cfg.shader_b ? 2u : 1u;
    const uint32_t sampler_binding = cfg.shader_b ? 1u : 0u;
    VkDescriptorSetLayoutBinding b[7] = {};
    const uint32_t nb = first_output + outputs;
    for (uint32_t i = 0; i < nb; i++)
    {
        b[i].binding = i;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        b[i].descriptorType = i >= first_output ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                              : i == sampler_binding ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                                     : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    }
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    {
        VkDescriptorSetLayoutCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        ci.bindingCount = nb;
        ci.pBindings = b;
        REP_STEP("set layout", vkCreateDescriptorSetLayout(device, &ci, nullptr, &set_layout));
    }
    VkPipelineLayout playout = VK_NULL_HANDLE;
    {
        VkPipelineLayoutCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        ci.setLayoutCount = 1;
        ci.pSetLayouts = &set_layout;
        REP_STEP("pipeline layout", vkCreatePipelineLayout(device, &ci, nullptr, &playout));
    }
    VkPipeline pipeline = VK_NULL_HANDLE;
    {
        VkComputePipelineCreateInfo ci = {};
        ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = module;
        ci.stage.pName = "main";
        ci.layout = playout;
        REP_STEP("pipeline (compile)", vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipeline));
    }

    /* the source: the frame image's size and format; tiled = the LSFG frame image's usage flags */
    const VkImageUsageFlags source_usage =
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
        (cfg.tiled_source ? (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT) : 0u);
    VkImage images[6] = {};
    VkImageView views[6] = {};
    if (!rep_image(device, allocator, LSFG_W, LSFG_H, VK_FORMAT_R8G8B8A8_UNORM, source_usage, &images[0], &views[0],
                   cfg.tiled_source ? "source (tiled usage)" : "source (linear usage)"))
        return REP_SETUP;
    static const uint32_t a_size[2][2] = {{1920, 1080}, {960, 540}};
    static const uint32_t b_size[5][2] = {{3840, 2160}, {1920, 1080}, {960, 540}, {480, 270}, {240, 135}};
    for (uint32_t i = 0; i < outputs; i++)
    {
        const uint32_t w = cfg.shader_b ? b_size[i][0] : a_size[i][0];
        const uint32_t h = cfg.shader_b ? b_size[i][1] : a_size[i][1];
        if (!rep_image(device, allocator, w, h, cfg.shader_b ? VK_FORMAT_R32_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM,
                       VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &images[1 + i], &views[1 + i], "output"))
            return REP_SETUP;
    }
    VkSampler sampler = VK_NULL_HANDLE;
    {
        VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        if (cfg.border_sampler)
        {
            /* LSFG's border sampler (the hang dump's S# 000001b6 00f00000 09500000 00000000) */
            si.magFilter = si.minFilter = VK_FILTER_LINEAR;
            si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
            si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
            si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        }
        else
        {
            si.magFilter = si.minFilter = VK_FILTER_NEAREST;
            si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        }
        REP_STEP("sampler", vkCreateSampler(device, &si, nullptr, &sampler));
    }
    VkBuffer ubo = VK_NULL_HANDLE;
    if (cfg.shader_b)
    {
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = 256;
        bci.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
        VmaAllocationCreateInfo aci = {};
        aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocation alloc = VK_NULL_HANDLE;
        VmaAllocationInfo info = {};
        REP_STEP("uniform buffer", vmaCreateBuffer(allocator, &bci, &aci, &ubo, &alloc, &info));
        if (!info.pMappedData)
        {
            flog(REP_LOG, "  uniform buffer not mapped -> not run\n");
            return REP_SETUP;
        }
        const float weights[4] = {0.299f, 0.587f, 0.114f, 0.0f};
        memcpy(info.pMappedData, weights, sizeof(weights));
        ps5vk_flush_cpu_cache(info.pMappedData, sizeof(weights));
    }
    VkDescriptorSet set = VK_NULL_HANDLE;
    {
        const VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
                                            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1},
                                            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 5}};
        VkDescriptorPoolCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = 1;
        ci.poolSizeCount = 3;
        ci.pPoolSizes = ps;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        REP_STEP("descriptor pool", vkCreateDescriptorPool(device, &ci, nullptr, &pool));
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &set_layout;
        REP_STEP("descriptor set", vkAllocateDescriptorSets(device, &ai, &set));
        VkDescriptorBufferInfo dbi = {ubo, 0, 256};
        VkDescriptorImageInfo dii[6] = {};
        VkWriteDescriptorSet w[7] = {};
        uint32_t nw = 0;
        if (cfg.shader_b)
        {
            w[nw] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w[nw].dstSet = set;
            w[nw].dstBinding = 0;
            w[nw].descriptorCount = 1;
            w[nw].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            w[nw].pBufferInfo = &dbi;
            nw++;
        }
        dii[0].sampler = sampler;
        dii[0].imageView = views[0];
        dii[0].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        w[nw] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[nw].dstSet = set;
        w[nw].dstBinding = sampler_binding;
        w[nw].descriptorCount = 1;
        w[nw].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[nw].pImageInfo = &dii[0];
        nw++;
        for (uint32_t i = 0; i < outputs; i++)
        {
            dii[1 + i].imageView = views[1 + i];
            dii[1 + i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            w[nw] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w[nw].dstSet = set;
            w[nw].dstBinding = first_output + i;
            w[nw].descriptorCount = 1;
            w[nw].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            w[nw].pImageInfo = &dii[1 + i];
            nw++;
        }
        vkUpdateDescriptorSets(device, nw, w, 0, nullptr);
    }
    VkQueue queue = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    {
        vkGetDeviceQueue(device, qf, 0, &queue);
        VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.queueFamilyIndex = qf;
        VkCommandPool cpool = VK_NULL_HANDLE;
        REP_STEP("command pool", vkCreateCommandPool(device, &pci, nullptr, &cpool));
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = cpool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        REP_STEP("command buffer", vkAllocateCommandBuffers(device, &ai, &cmd));
        if (!queue)
            return REP_SETUP;
    }
    {
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        REP_STEP("begin", vkBeginCommandBuffer(cmd, &bi));
        VkImageMemoryBarrier ib[6] = {};
        for (uint32_t i = 0; i <= outputs; i++)
        {
            ib[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            ib[i].dstAccessMask = i == 0 ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_SHADER_WRITE_BIT;
            ib[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            ib[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
            ib[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib[i].image = images[i];
            ib[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        }
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                             nullptr, 0, nullptr, outputs + 1, ib);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, playout, 0, 1, &set, 0, nullptr);
        vkCmdDispatch(cmd, 60, 34, 1);
        REP_STEP("record (end)", vkEndCommandBuffer(cmd));
    }
    VkFence fence = VK_NULL_HANDLE;
    {
        VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        REP_STEP("fence", vkCreateFence(device, &fci, nullptr, &fence));
    }
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    const uint64_t t0 = tsc();
    const VkResult sr = vkQueueSubmit(queue, 1, &si, fence);
    const VkResult wr = sr == VK_SUCCESS ? vkWaitForFences(device, 1, &fence, VK_TRUE, 5000000000ull) : sr;
    const uint64_t t1 = tsc();
    const bool done = sr == VK_SUCCESS && wr == VK_SUCCESS;
    flog(REP_LOG, "  submit %d, wait %d (%llu us) -> %s\n", (int)sr, (int)wr,
         (unsigned long long)(TSC_NS(t0, t1) / 1000),
         done ? "COMPLETED" : "DID NOT COMPLETE (see /data/gta6-hang.txt/.bin for its packets + table)");
    if (done)
        rep_free(device, allocator);
    return done ? REP_OK : REP_HUNG;
}

static const replica_cfg k_replicas[] = {
    {"R1 replica A (32x32, 4 KiB LDS + barrier), linear 4K source, nearest clamp-to-edge", false, false, false},
    {"R2 replica A, tiled 4K source (the LSFG frame image's usage, COLOR_ATTACHMENT)", false, true, false},
    {"R3 replica A, tiled 4K source + LSFG's border sampler", false, true, true},
    {"R4 replica B (UBO + five R32F mips, LDS + barrier per level), tiled source + border sampler", true, true, true},
};

static int replica_phase(VkDevice device, VmaAllocator allocator, uint32_t qf)
{
    for (uint32_t i = 0; i < sizeof(k_replicas) / sizeof(k_replicas[0]); i++)
    {
        const int r = run_replica(device, allocator, qf, k_replicas[i]);
        if (r == REP_HUNG)
        {
            flog(REP_LOG, "STOP: the first replica that does not complete is the one above\n");
            return REP_HUNG;
        }
    }
    flog(REP_LOG, "all replicas ran (a 'not run' above means setup failed, not a hang)\n");
    return REP_OK;
}

extern "C" __attribute__((visibility("default"))) int module_start(long argc, const void *argp)
{
    (void)argp;

    /* The threadblob calls the entry as `entry(s)` (one arg), so the shared struct
     * arrives in rdi = argc, not in rsi = argp. Read it from argc. */
    const struct alloc_shared *sh = (const struct alloc_shared *)(uintptr_t)argc;
    if (sh && sh->fn_malloc)
        lsfg_heap_init((void *(*)(size_t))sh->fn_malloc, (void (*)(void *))sh->fn_free,
                       (void *(*)(size_t, size_t))sh->fn_calloc, (void *(*)(void *, size_t))sh->fn_realloc,
                       (int (*)(void **, size_t, size_t))sh->fn_posix_memalign);

    /* 13.00: hand the driver the device-memory pool the reghook mapped early, BEFORE any Vulkan call
     * allocates device memory. Our injected thread can't map much direct memory late (EAGAIN); the
     * driver bump-allocates from this pool instead. (ps5vk_gta6_set_pool declared at file scope.) */
    if (sh && sh->pool_base && sh->pool_bytes)
        ps5vk_gta6_set_pool((void *)(uintptr_t)sh->pool_base, sh->pool_bytes);

    /* diagnostic: dump what the module reads from the shared struct; also reset the
     * driver's fd-level [dbg] marker file (the driver appends to it) for this run */
    {
        int fdd = open("/data/gta6-lsfg-dbg.txt", O_WRONLY | O_CREAT | O_TRUNC, 0777);
        if (fdd >= 0)
            close(fdd);
        /* this launch's probe results start empty, so a stale file never reads as a result */
        ftrunc("/data/gta6-probe.txt");
        ftrunc(IMG_LOG);
        ftrunc(GOLD_LOG);
        ftrunc(REP_LOG);
        ftrunc("/data/gta6-isa-all.txt"); /* the driver appends every pipeline's ISA (patch_driver_isaall.py) */
        ftrunc("/data/gta6-chain.txt");
        ftrunc("/data/gta6-worker.txt");
        ftrunc("/data/gta6-timing.txt");
        /* the loop's counters and the driver's hang files: empty unless THIS run writes them
         * (run 222708 read stale ones from the run before) */
        ftrunc("/data/gta6-lsfg-run.txt");
        ftrunc("/data/gta6-lsfg-agc.txt");
        ftrunc("/data/gta6-hang.txt");
        ftrunc("/data/gta6-hang.bin");
        int fd = open("/data/gta6-lsfg-heap.txt", O_WRONLY | O_CREAT | O_TRUNC, 0777);
        if (fd >= 0)
        {
            char buf[128];
            char *p = buf;
            hex64(p, sh ? (uint64_t)sh->fn_malloc : 0);
            p += 16;
            *p++ = ' ';
            hex64(p, sh ? (uint64_t)sh->fn_free : 0);
            p += 16;
            *p++ = ' ';
            hex64(p, sh ? (uint64_t)sh->fn_calloc : 0);
            p += 16;
            *p++ = ' ';
            hex64(p, sh ? (uint64_t)sh->fn_realloc : 0);
            p += 16;
            *p++ = ' ';
            hex64(p, sh ? (uint64_t)sh->fn_posix_memalign : 0);
            p += 16;
            *p++ = '\n';
            (void)!write(fd, buf, (size_t)(p - buf));
            close(fd);
        }
    }

    /* run the full C runtime init the driver's shader compiler needs (libc env + static ctors) */
    _init_env(nullptr);
    _init();

    /* record any driver segfault (PC / SP / fault address) for diagnosis */
    {
        struct sigaction sa = {};
        sa.sa_sigaction = crash_handler;
        sa.sa_flags = SA_SIGINFO;
        sigemptyset(&sa.sa_mask);
        (void)sigaction(SIGSEGV, &sa, nullptr);
    }

    /* allocator self-test: small (system) then large (direct memory) */
    lsfg_mark(61);
    void *t1 = malloc(64);
    if (t1)
        *(volatile char *)t1 = 0x5a;
    lsfg_mark(64);
    free(t1);
    lsfg_mark(65);
    void *t2 = malloc(32u * 1024u * 1024u);
    if (t2)
    {
        *(volatile char *)t2 = 0x5a;
        *(volatile char *)((char *)t2 + 32u * 1024u * 1024u - 1) = 0x5a;
    }
    lsfg_mark(66);
    free(t2);
    lsfg_mark(67);

    /* TLS state documentation: the fs:0 thread pointer (PROVEN to reference unmapped
     * memory on this thread - the reason per-thread pthread keys are unusable here,
     * replaced by the process-global emutls_simple.cpp). Destructive probes removed. */
    lsfg_mark(71);
    {
        uint64_t fsbase = 0;
        __asm__ volatile("movq %%fs:0, %0" : "=r"(fsbase));
        const uint64_t d1[8] = {fsbase, 0, 0, 0, 0, 0, 0, 0};
        heap_dump(d1, 8);
    }
    lsfg_mark(72);

    /* reproduce the driver's compile-stack pattern: malloc 32MB (-> direct memory), then
     * pthread_attr_setstack + pthread_create, and a TLS probe in the worker. If
     * pthread_getspecific faults there (the emutls/ACO crash signature), the last marker
     * before the fault names the broken step. */
    lsfg_mark(81);
    {
        void *stk = malloc(32u * 1024u * 1024u);
        pthread_attr_t attr;
        int rc_set = -99, rc_create = -99;
        pthread_t th = {};
        if (stk && pthread_attr_init(&attr) == 0)
        {
            rc_set = pthread_attr_setstack(&attr, stk, 32u * 1024u * 1024u);
            if (rc_set == 0)
                rc_create = pthread_create(&th, &attr, test_worker, nullptr);
            pthread_attr_destroy(&attr);
        }
        if (rc_create == 0)
        {
            pthread_join(th, nullptr);
            lsfg_mark(82);
        }
    }

    /* 1. load the driver's global vk* functions, then create the instance */
    /* capture the game's stdout/stderr so the driver's own compile diagnostics (its printf/
     * fflush lines in ps5vk_compile_worker, Mesa/ACO messages, vtn_fail) land in a readable file */
    {
        int fd = open("/data/gta6-lsfg-stdout.txt", O_WRONLY | O_CREAT | O_TRUNC, 0777);
        int rc1 = -99, rc2 = -99;
        if (fd >= 0)
        {
            rc1 = dup2(fd, 1);
            rc2 = dup2(fd, 2);
            if (fd > 2)
                close(fd);
        }
        /* fd-level sanity: proves the redirect state regardless of stdio */
        {
            const char live[] = "redirect live\n";
            (void)!write(2, live, sizeof(live) - 1);
            int fh = open("/data/gta6-lsfg-heap.txt", O_WRONLY | O_CREAT | O_APPEND, 0777);
            if (fh >= 0)
            {
                char buf[64];
                char *p = buf;
                hex64(p, (uint64_t)(int64_t)fd);
                p += 16;
                *p++ = ' ';
                hex64(p, (uint64_t)(int64_t)rc1);
                p += 16;
                *p++ = ' ';
                hex64(p, (uint64_t)(int64_t)rc2);
                p += 16;
                *p++ = '\n';
                (void)!write(fh, buf, (size_t)(p - buf));
                close(fh);
            }
        }
    }
    mark(1);
    if (!Vulkan::LoadVulkanLibrary())
        return 1;
    mark(2);
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    ai.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &ai;
    VkInstance instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS)
        return 2;
    mark(3);
    if (!Vulkan::LoadVulkanInstanceFunctions(instance))
        return 3;

    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    if (count == 0 || vkEnumeratePhysicalDevices(instance, &count, &pd) != VK_SUCCESS)
        return 4;
    uint32_t qcount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qcount, nullptr);
    VkQueueFamilyProperties qfprops[8];
    if (qcount > 8)
        qcount = 8;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qcount, qfprops);
    uint32_t qf = 0xffffffff;
    for (uint32_t i = 0; i < qcount; i++)
        if (qfprops[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)
        {
            qf = i;
            break;
        }
    if (qf == 0xffffffff)
        return 5;
    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = qf;
    qi.queueCount = 1;
    qi.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qi;
    VkDevice device = VK_NULL_HANDLE;
    if (vkCreateDevice(pd, &dci, nullptr, &device) != VK_SUCCESS)
        return 6;
    mark(4);
    if (!Vulkan::LoadVulkanDeviceFunctions(device))
        return 7;

    /* 2. VMA allocator */
    VmaAllocatorCreateInfo vci = {};
    vci.vulkanApiVersion = VK_API_VERSION_1_1;
    vci.flags = VMA_ALLOCATOR_CREATE_EXTERNALLY_SYNCHRONIZED_BIT;
    vci.physicalDevice = pd;
    vci.device = device;
    vci.instance = instance;
    VmaAllocator allocator = VK_NULL_HANDLE;
    if (vmaCreateAllocator(&vci, &allocator) != VK_SUCCESS)
        return 8;
    mark(5);

    /* ---- the probes, BEFORE the LSFG backend takes its ~1 GB of the 4 GiB address window
     * (after it, a 2 MiB-aligned tiled 4K image no longer fits: run 222211). In order, each
     * only if the one before completed (a dispatch that never completes may hold the GPU, so
     * nothing after it would mean anything):
     *  1. the c0 buffer probe (proven in-game: the control for this launch),
     *  2. the c0-images probe (image descriptors),
     *  3. raw golden dispatches stepping up to the hung LSFG dispatch's shape,
     *  4. the mipmaps mini-replica: the hung pass's ingredients one at a time.
     * Every outcome is in its own /data file; the frame loop arms only if all completed. ---- */
    /* worker build: the probes are proven (runs 214011..222708) and only take window space */
    static const bool k_run_probes = false;
    if (k_run_probes)
    {
        if (!run_compute_probe(device, allocator, qf))
        {
            flog(GOLD_LOG, "not run: the c0 buffer probe did not complete this time\n");
            return 20;
        }
        if (run_image_probe(pd, device, qf) == IMG_FAILED)
        {
            flog(GOLD_LOG, "not run: the image probe did not complete\n");
            return 21;
        }
        if (golden_phase() == G_HUNG)
            return 22;
        if (replica_phase(device, allocator, qf) == REP_HUNG)
            return 23;
    }

    /* 3. the player's Lossless.dll -> SPIR-V shader modules */
    const std::string path = lsfg::FindLosslessDll(LSFG_FOLDER);
    lsfg::ShaderModules modules;
    if (lsfg::LoadShaderModules(path, modules) != lsfg::LosslessStatus::Ok)
        return 9;
    mark(6);

    /* 4. the LSFG backend */
    if (!vkGetPhysicalDeviceFormatProperties) return 12;
    if (!vkCreateSampler) return 13;
    if (!vkCreateComputePipelines) return 14;
    if (!vkCreateImage) return 15;
    if (!vkCreateImageView) return 16;
    if (!vkCreateDescriptorPool) return 17;
    if (!vkCreatePipelineLayout) return 18;
    if (!vkAllocateDescriptorSets) return 19;

    /* manual probe of Backend::Create's first steps, with markers, to localise the crash */
    mark(6);
    {
        VkFormatProperties props = {};
        vkGetPhysicalDeviceFormatProperties(pd, VK_FORMAT_R8G8B8A8_UNORM, &props);
        vkGetPhysicalDeviceFormatProperties(pd, VK_FORMAT_R16G16B16A16_SFLOAT, &props);
        vkGetPhysicalDeviceFormatProperties(pd, VK_FORMAT_R8_UNORM, &props);
    }
    mark(8);
    {
        VkSamplerCreateInfo sci = {};
        sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        sci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        VkSampler probe = VK_NULL_HANDLE;
        (void)vkCreateSampler(device, &sci, nullptr, &probe);
        if (probe != VK_NULL_HANDLE)
            vkDestroySampler(device, probe, nullptr);
    }
    mark(9);

    /* ---- zero-copy (patch_lsfg_zerocopy.py): LSFG's frame and output images IN our display buffers.
     * The m2r reghook's buffer addresses are needed before Backend::Create; each buffer becomes a
     * borrowed VkDeviceMemory (the driver's ps5vk_gta6_memory_at). 32 MiB each: what a tiled 4K image
     * asks for; its padding past the 30x17 tiles is never touched. Pair p = (gen our_bufs[2p],
     * real our_bufs[2p+1]). Anything missing -> the copying path. ---- */
#if G6_ZEROCOPY
    bool zc_wanted = false;
    {
        volatile struct reg_shared *reg = (volatile struct reg_shared *)REG_STRUCT_ADDR;
        if (reg->magic == REG_MAGIC_MIRROR && reg->expanded == 1)
        {
            VkDeviceMemory mem[4] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
            int32_t rc[4] = {-1, -1, -1, -1};
            bool ok = true;
            for (int k = 0; k < 4; k++)
            {
                if (reg->buf_virt[k] != 0)
                    rc[k] = (int32_t)ps5vk_gta6_memory_at(device, (void *)(uintptr_t)reg->buf_virt[k], 0x2000000ull,
                                                          &mem[k]);
                ok = ok && rc[k] == 0;
            }
            flog("/data/gta6-worker.txt", "zero-copy memories: rc %d %d %d %d at %llx %llx %llx %llx -> %s\n", rc[0],
                 rc[1], rc[2], rc[3], (unsigned long long)reg->buf_virt[0], (unsigned long long)reg->buf_virt[1],
                 (unsigned long long)reg->buf_virt[2], (unsigned long long)reg->buf_virt[3],
                 ok ? "binding LSFG's frames + outputs" : "copying path");
            if (ok)
            {
                lsfg::g_bind_outputs[0] = mem[0]; /* pair 0 generated (our index 2) */
                lsfg::g_bind_frames[0] = mem[1];  /* pair 0 real      (our index 3) */
                lsfg::g_bind_outputs[1] = mem[2]; /* pair 1 generated (our index 4) */
                lsfg::g_bind_frames[1] = mem[3];  /* pair 1 real      (our index 5) */
                zc_wanted = true;
            }
        }
        else
            flog("/data/gta6-worker.txt", "zero-copy: no reghook buffers (magic %llx expanded %llu) -> copying path\n",
                 (unsigned long long)reg->magic, (unsigned long long)reg->expanded);
    }
#endif

    std::string error;
    const float g_flow = flow_scale_wanted();
    flog("/data/gta6-worker.txt", "lsfg: optical flow scale %.2f (%s)\n", (double)g_flow,
         g_flow == G6_FLOW_SCALE ? "build default" : "a /data/gta6-fg-flow* override");
#if defined(G6_LSFG_QUALITY) && G6_LSFG_QUALITY
    flog("/data/gta6-worker.txt", "lsfg: LSFG 3.1 QUALITY shader set (DLL ids 304-328, patch_lsfg_quality.py)\n");
#else
    flog("/data/gta6-worker.txt", "lsfg: LSFG 3.1 performance shader set\n");
#endif
    /* global, never freed: the module and its frame loop live for the process */
    g_backend = new lsfg::Backend();
    /* wide_flow: -1 = auto (probe the driver's storage-image support; ps5vk takes no
     * R8_UNORM storage image, so the flow images go into R32_SFLOAT with the shaders'
     * r8 storage declarations retyped - the port's designed path). 0 forced the R8
     * path and vkCreateImage refused it (VK_ERROR_FORMAT_NOT_SUPPORTED). */
    bool created = g_backend->Create(pd, device, allocator, modules, LSFG_W, LSFG_H, LSFG_FORMAT, g_flow, error, -1);
#if G6_ZEROCOPY
    if (!created && zc_wanted)
    {
        /* the zero-copy binding refused: the copying path, with LSFG's own images */
        flog("/data/gta6-worker.txt", "zero-copy Backend::Create failed (%s) -> retrying with LSFG's own images\n",
             error.c_str());
        lsfg::g_bind_frames[0] = lsfg::g_bind_frames[1] = VK_NULL_HANDLE;
        lsfg::g_bind_outputs[0] = lsfg::g_bind_outputs[1] = VK_NULL_HANDLE;
        zc_wanted = false;
        error.clear();
        g_backend = new lsfg::Backend();
        created = g_backend->Create(pd, device, allocator, modules, LSFG_W, LSFG_H, LSFG_FORMAT, g_flow, error, -1);
    }
#endif
    if (!created)
    {
        int fde = open("/data/gta6-lsfg-err.txt", O_WRONLY | O_CREAT | O_TRUNC, 0777);
        if (fde >= 0)
        {
            (void)!write(fde, error.c_str(), error.size());
            (void)!write(fde, "\n", 1);
            close(fde);
        }
        return 10;
    }
#if G6_ZEROCOPY
    /* zero-copy only if both outputs and both (unmapped, bound) frame images took */
    g_zero_copy = zc_wanted && g_backend->TwoTargets() && g_backend->FrameMapped() == nullptr;
    flog("/data/gta6-worker.txt", "frame step: %s (two targets %d, frame mapped %p)\n",
         g_zero_copy ? "ZERO-COPY" : "copying", g_backend->TwoTargets() ? 1 : 0, g_backend->FrameMapped());
#endif
    mark(7);

    if (write_marker("LSFG backend initialized inside GTA VI\n") != 0)
        return 11;

#if G6_BRINGUP_ONLY
    /* 13.00 foundation test: the in-process loader's file-load + the whole LSFG bring-up (Vulkan
     * device, VMA, shaders parsed, all 76 compute pipelines compiled via Backend::Create above) are
     * done and the marker is written. Stop here - do NOT run the probes / chain test or arm the frame
     * loop, so nothing touches presentation. Validates the loader + driver + LSFG stack on 13.00 with
     * add0's picture. The module thread then idles (heartbeat); the game keeps running. */
    flog("/data/gta6-worker.txt",
         "G6_BRINGUP_ONLY: in-process load + LSFG up, 76 pipelines compiled, frame loop NOT armed\n");
    return 0;
#endif

    /* ---- the own-thread chain test (run 222708: every ingredient of the hung mipmaps pass
     * completes in a replica, from THIS thread). The frame loop records + submits from inside
     * the game's SetFlip, on the game's own render thread, and then blocks that thread on the
     * marker. Here the loop's first two frames run from this thread instead: count 0 (the
     * chain's prepare: a clear) and count 1 (the shared passes, mipmaps first - the step that
     * hangs in the hook). If they complete, the loop then continues at count 2 inside the hook,
     * so one launch shows both. -> /data/gta6-chain.txt
     * Off in the worker build: the worker runs the whole chain from a module thread anyway. ---- */
    /* label build: ON again, for 3 frames (counts 0-2) - the warm-up, including the ~5 s first
     * generation, has to happen here: once the hook replaces the game's flips, the game waits on
     * every frame the worker has not flipped yet */
    static const bool k_run_chain_test = true;
    if (k_run_chain_test)
    {
        const char *const CHAIN_LOG = "/data/gta6-chain.txt";
        VkCommandPool cpool = VK_NULL_HANDLE;
        VkCommandBuffer tcmd = VK_NULL_HANDLE;
        VkQueue tqueue = VK_NULL_HANDLE;
        VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = qf;
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        vkGetDeviceQueue(device, qf, 0, &tqueue);
        if (vkCreateCommandPool(device, &pci, nullptr, &cpool) != VK_SUCCESS || !tqueue)
            return 24;
        ai.commandPool = cpool;
        if (vkAllocateCommandBuffers(device, &ai, &tcmd) != VK_SUCCESS)
            return 24;
        VkFence tfence = VK_NULL_HANDLE;
        VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateFence(device, &fci, nullptr, &tfence) != VK_SUCCESS)
            return 24;
        for (int frame = 0; frame < 3; frame++)
        {
            VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            (void)vkResetFences(device, 1, &tfence);
            (void)vkResetCommandBuffer(tcmd, 0);
            (void)vkBeginCommandBuffer(tcmd, &bi);
            const bool made = g_backend->Record(tcmd);
            const VkResult er = vkEndCommandBuffer(tcmd);
            VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1;
            si.pCommandBuffers = &tcmd;
            const uint64_t t0 = tsc();
            const VkResult sr = er == VK_SUCCESS ? vkQueueSubmit(tqueue, 1, &si, tfence) : er;
            const VkResult wr = sr == VK_SUCCESS ? vkWaitForFences(device, 1, &tfence, VK_TRUE, 5000000000ull) : sr;
            const uint64_t t1 = tsc();
            const bool done = er == VK_SUCCESS && sr == VK_SUCCESS && wr == VK_SUCCESS;
            flog(CHAIN_LOG, "own-thread frame %d (%s): end %d submit %d wait %d (%llu us), made %d -> %s\n", frame,
                 frame == 0 ? "count 0: prepare"
                 : frame == 1 ? "count 1: the shared passes, mipmaps first"
                              : "count 2: shared + the first generation (the slow warm-up)",
                 (int)er, (int)sr,
                 (int)wr, (unsigned long long)(TSC_NS(t0, t1) / 1000), made ? 1 : 0,
                 done ? "COMPLETED" : "DID NOT COMPLETE (hang dump: /data/gta6-hang.txt/.bin)");
            if (!done)
            {
                flog(CHAIN_LOG, "STOP: the chain hangs from the module's own thread too -> it is the passes, "
                                "not the flip thread\n");
                return 24;
            }
        }
        flog(CHAIN_LOG, "the chain's first two frames COMPLETED from the module's own thread; the frame loop "
                        "continues at count 2 inside the game's flip hook\n");
    }

    /* ---- M3d: arm the frame loop ---- */
    /* (a) the m2r reghook's struct: our registered display buffers + the game's own.
     * One run saw this stale (clobbered mid-gameplay or a reghook re-entry); retry and
     * dump the raw values so the failure mode is visible. */
    {
        volatile struct reg_shared *reg = (volatile struct reg_shared *)REG_STRUCT_ADDR;
        for (int attempt = 0; attempt < 3; attempt++)
        {
            if (reg->magic == REG_MAGIC_MIRROR && reg->expanded == 1)
                break;
            if (attempt == 2)
            {
                int fde = open("/data/gta6-lsfg-err.txt", O_WRONLY | O_CREAT | O_TRUNC, 0777);
                if (fde >= 0)
                {
                    const uint64_t d[8] = {reg->magic, reg->expanded, reg->buf_virt[0], reg->buf_virt[1],
                                           reg->buf_virt[2], reg->buf_virt[3], reg->our_start, reg->final_count};
                    char buf[8 * 17];
                    char *p = buf;
                    for (int i = 0; i < 8; i++)
                    {
                        hex64(p, d[i]);
                        p += 16;
                        *p++ = (i == 7) ? '\n' : ' ';
                    }
                    (void)!write(fde, buf, (size_t)(p - buf));
                    close(fde);
                }
                return 12;
            }
            usleep(500000);
        }
        for (int i = 0; i < 4; i++)
            g_our_bufs[i] = reg->buf_virt[i];
        g_our_start = reg->our_start;
        g_buf_bytes = reg->buf_bytes;
        g_reg_handle = (int32_t)reg->last[0]; /* handle, set, start, count, attr of the game's call */
    }
    /* (b) the command pool/buffer and the queue */
    {
        VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        if (vkCreateCommandPool(device, &pci, nullptr, &g_pool) != VK_SUCCESS)
            return 13;
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = g_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(device, &ai, &g_cmd) != VK_SUCCESS)
            return 14;
        /* timing build: the present copy's own command buffer, and the empty ping (recorded once) */
        if (vkAllocateCommandBuffers(device, &ai, &g_cmd2) != VK_SUCCESS ||
            vkAllocateCommandBuffers(device, &ai, &g_cmd_ping) != VK_SUCCESS)
            return 14;
        {
            VkCommandBufferBeginInfo pbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            if (vkBeginCommandBuffer(g_cmd_ping, &pbi) != VK_SUCCESS || vkEndCommandBuffer(g_cmd_ping) != VK_SUCCESS)
                return 14;
        }
        vkGetDeviceQueue(device, qf, 0, &g_queue);
        if (!g_queue)
            return 15;
    }
    /* (b2) the tiled present image: the frame images' usage (COLOR_ATTACHMENT -> 64KB_R_X tiles,
     * the layout they take the game's frames in), CPU-mapped. After LSFG the 4 GiB window may
     * have no room for a new VMA block (run 222211), so ask for a dedicated allocation then.
     * Without it, the linear output is copied as is (the picture would be scrambled). */
    /* patch_lsfg_output_tiled.py makes LSFG's output itself tiled (ps5vk gives tiled images 2 MiB
     * alignment, linear ones 256 B): then the copy-out is a plain memcpy of the output and no
     * present image or CPU tiling copy is needed (that copy cost ~50 ms a frame, run 224709) */
    bool output_tiled = false;
    {
        VkMemoryRequirements oreq = {};
        vkGetImageMemoryRequirements(device, g_backend->OutputImage(), &oreq);
        output_tiled = oreq.alignment >= 0x200000;
        flog("/data/gta6-worker.txt", "output image: %llu bytes, alignment %llu -> %s\n",
             (unsigned long long)oreq.size, (unsigned long long)oreq.alignment,
             output_tiled ? "tiled: copied out directly" : "linear: tiled through the present image");
        if (output_tiled)
            g_present_state = 2;
    }
    if (!output_tiled)
    {
        const char *const WORKER_LOG = "/data/gta6-worker.txt";
        VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = LSFG_FORMAT;
        ii.extent = {LSFG_W, LSFG_H, 1};
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VmaAllocationCreateInfo aci = {};
        aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocation alloc = VK_NULL_HANDLE;
        VmaAllocationInfo info = {};
        VkResult r = vmaCreateImage(allocator, &ii, &aci, &g_present, &alloc, &info);
        bool dedicated = false;
        if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY)
        {
            aci.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
            r = vmaCreateImage(allocator, &ii, &aci, &g_present, &alloc, &info);
            dedicated = true;
        }
        VkMemoryRequirements req = {};
        if (r == VK_SUCCESS)
            vkGetImageMemoryRequirements(device, g_present, &req);
        g_present_mapped = r == VK_SUCCESS ? info.pMappedData : nullptr;
        if (!g_present_mapped)
            g_present = VK_NULL_HANDLE;
        g_present_state = g_present_mapped ? 1 : -1;
        flog(WORKER_LOG, "present image: %d%s, %llu bytes, alignment %llu, mapped %p -> %s\n", (int)r,
             dedicated ? " (dedicated after a block OOM)" : "", (unsigned long long)req.size,
             (unsigned long long)req.alignment, g_present_mapped,
             g_present_mapped ? "tiled copy-out" : "NONE: the linear output goes out as is (scrambled)");
    }
    /* (b2b) the frame label the hook has the GPU write at the end of each game frame (bottom of pipe,
     * after a colour flush): GPU-visible direct memory, zeroed */
    {
        int64_t phys = -1;
        void *addr = nullptr;
        const int32_t arc = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), 0x4000, 0x4000, 12, &phys);
        const int32_t mrc = arc == 0 ? sceKernelMapDirectMemory(&addr, 0x4000, 0x33, 0, phys, 0x4000) : -1;
        flog("/data/gta6-worker.txt", "frame label: alloc 0x%08x map 0x%08x at %p\n", (unsigned)arc, (unsigned)mrc,
             addr);
        if (arc != 0 || mrc != 0 || !addr)
            return 19;
        memset(addr, 0, 0x4000);
        ps5vk_flush_cpu_cache(addr, 0x4000);
        g_label = (volatile uint32_t *)addr;
        /* the limiter's period in this console's own TSC ticks (run 233835 assumed 1596 MHz) */
        const uint64_t hz = sceKernelGetTscFrequency();
        if (hz > 100000000ull)
            g_tsc_hz = hz;
        g_period_ticks = (uint64_t)((double)FRAME_PERIOD_NS * (double)g_tsc_hz / 1e9);
        flog("/data/gta6-worker.txt", "tsc %llu Hz (kernel %llu): limiter period %llu ticks\n",
             (unsigned long long)g_tsc_hz, (unsigned long long)hz, (unsigned long long)g_period_ticks);
#if G6_MULTIGEN
        /* 40->120: 120 Hz -> 2 generated per real at a 40 fps base, 60 Hz -> 1 at 30 (loop_label_multi.inc) */
        if (g_reg_handle >= 0)
            measure_refresh(g_reg_handle);
        else
            flog("/data/gta6-worker.txt", "refresh: no game handle in m2inj's struct -> 1 generated per real, 30 fps\n");
#endif
    }
    /* (b3) the frame worker: an 8 MiB stack, the pthread_attr_setstack + pthread_create pattern proven
     * at markers 81-83. It idles until the hook publishes a frame.
     * 13.00 (runs fg60-run2/run3): the stack used to be malloc'd, and there it came back NULL - heap.cpp's
     * 64 MiB direct chunks never allocate late from this thread under the backport shim and the system
     * heap can't do 8 MiB - so the loop never armed (return 18). It is now static: page-aligned .bss in
     * the module's own image, i.e. in the region hook2 pre-allocates (32 MiB; the image needs ~28 MiB
     * with it). The heap's chunk stats go into the log line to show why its chunks fail. */
    {
        const char *const WORKER_LOG = "/data/gta6-worker.txt";
        const size_t stack_bytes = sizeof(g_worker_stack);
        void *stk = g_worker_stack;
        int h_tries = -1, h_chunks = -1, h_records = -1;
        int32_t h_alloc_rc = 0, h_map_rc = 0;
        lsfg_heap_stats(&h_tries, &h_chunks, &h_alloc_rc, &h_map_rc, &h_records);
        flog(WORKER_LOG, "heap: kernel chunk tries %d, chunks held %d, last alloc rc 0x%08x map rc 0x%08x, blocks %d\n",
             h_tries, h_chunks, (unsigned)h_alloc_rc, (unsigned)h_map_rc, h_records);
        pthread_attr_t attr;
        pthread_t th = {};
        int rc_set = -99, rc_create = -99;
        if (stk && pthread_attr_init(&attr) == 0)
        {
            rc_set = pthread_attr_setstack(&attr, stk, stack_bytes);
            if (rc_set == 0)
                rc_create = pthread_create(&th, &attr, frame_worker, nullptr);
            pthread_attr_destroy(&attr);
        }
        g_worker_rc = rc_create;
        g_vkdevice = device; /* for the counters' compute-barrier status (loop_label.inc) */
        flog(WORKER_LOG, "worker: stack %p setstack %d create %d; compute barrier in effect: %u\n", stk, rc_set,
             rc_create, ps5vk_debug_compute_barrier(device));
        if (rc_create != 0)
            return 18;
#if G6_MULTIGEN
        /* the pipeline's present thread (loop_label_multi.inc): without it the worker presents itself */
        start_present_thread();
#endif
#if G6_MVVIEW
        mvview_init(device, allocator); /* the motion-vector view (mvview.inc, inline loop only) */
#endif
#if G6_MVFG
        mvfg_init(device, allocator); /* motion-vector frame generation (mvfg.inc), off until /data/gta6-fg-mvfg */
#endif
#if G6_VR
        vr_stereo_init(device, allocator); /* step 2's eye pairs (vr.inc), from mvfg's images */
        vr_start(); /* the PSVR2 output (vr.inc), idle until /data/gta6-fg-vr */
#endif
    }
    /* (c) install the per-flip hook. The GOT currently holds the loader payload's one-shot
     * blob hook (it restores only after this returns), so the TRUE original SetFlip comes
     * from the shared struct - and the payload leaves the GOT to us on success.
     * The .got page is RELRO: lift it RW for the store (the rtld's own mechanism). */
    {
        /* the driver's hang dumper is env-gated: turn it on so the first hung step's
         * GPU packets + descriptor tables land in /data for offline analysis */
        (void)setenv("PS5VK_HANG_DUMP", "/data/gta6-hang", 1);
        const uint64_t orig = sh ? sh->orig_setflip : 0;
        if (!orig || (orig >= GAME_BASE && orig < GAME_BASE + 0xe7c8000))
            return 16; /* the original must be a libSceAgc function */
        g_orig_setflip = orig;
        if (!write_setflip_got((uint64_t)(uintptr_t)&flip_hook))
            return 17; /* mprotect refused the RELRO lift */
        g_loop_ready = true;
    }
    write_counters("armed");
    return 0;
}

extern "C" __attribute__((visibility("default"))) int module_stop(long argc, const void *argp)
{
    (void)argc;
    (void)argp;
    return 0;
}

/* app_crt's _start references main; module_start is our entry, so this is a never-called stub */
int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    return 0;
}
