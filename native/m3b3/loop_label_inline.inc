/* loop_label_inline.inc (from loop_label_multi_3thread.inc) - the frame loop with 1 or 2 generated frames per real frame (2026-11-28, "40->120").
 * Staged as /tmp/loop_label.inc by setup.sh when G6_MULTIGEN=1; loop_label_paced.inc (item 15, the proven
 * 30->60 loop) stays the default. Same design as the paced loop (HANDOFF items 11-15), generalised:
 *  - before arming, module_start times the display's vblank on the game's handle (measure_refresh):
 *    ~120 Hz -> 2 generated per real (t = 1/3, 2/3) at a 40 fps base; ~60 Hz -> 1 (t = 1/2) at 30 fps.
 *    The hook's limiter period is (gens + 1) vblanks, so each real frame and each generated one is on
 *    screen for exactly one vblank: gen 1/3, gen 2/3, real (or gen 1/2, real).
 *  - the SetFlip hook keeps the limiter + display back-pressure (VideoOut holding > gens + 1 of our flips)
 *    and replaces the game's flip with a colour flush + a "frame N rendered" label in its own DCB.
 *  - THE GATE (gens 2): the hook holds the game's NEXT frame (its DCB is submitted after the hook returns)
 *    until the worker has submitted the chain for the previous frame, so our chain runs on the GPU right
 *    after that frame instead of queueing ~20 ms behind the next one (the "chain ~22 ms" of items 12-15).
 *    Bounded (12 ms); 8 timeouts in a row turn it off for the session (counted).
 *  - the worker records the chain BEFORE the label arrives (Record touches no pixels), so after the label
 *    only the copy-in and the submit stand between the game's frame and our chain.
 *  - presentation: our 4 registered buffers in rotation; before writing one, wait until VideoOut shows
 *    neither it nor a queued flip of it (the per-buffer guard: its last flip must be older than the one on
 *    screen). 3 flips per frame need that; the paced loop's two fixed pairs only fit 2.
 *  - pause/stop restore the game's own flip rate (gens: 1 = 30 at 60 Hz, 2 = 40 at 120 Hz), not a fixed 1. */

#include <sys/stat.h>

#define FLIP_RING 16
struct label_slot
{
    uint64_t handle, buf, mode, arg;
    uint32_t label;
    uint32_t near_bits;  /* VR step 3: the frame's near plane (upscaler inputs +0x40; its apply ran just before) */
    uint32_t cam_latest; /* VR step 3: the newest camera call then (vr.inc g_vr_cam_seq) */
};
static label_slot g_lslots[FLIP_RING];
static volatile uint64_t g_worker_done = 0; /* the last seq the worker finished (worker writes) */
static volatile uint32_t *g_label = nullptr; /* GPU-written: seq of the latest fully rendered frame */
static uint64_t g_label_wait_ns = 0, g_label_timeouts = 0, g_real_flips = 0, g_real_only = 0;
static uint64_t g_label_fallbacks = 0;
static int32_t g_last_real_rc = 0;
static uint64_t g_arms = 1, g_pauses = 0, g_real_fallback_flips = 0;

/* ---- display pacing (items 14-15) + the multi-generation settings ---- */
extern "C" int32_t sceVideoOutGetFlipStatus(int32_t handle, uint64_t status[16]);
extern "C" int32_t sceVideoOutWaitVblank(int32_t handle);
extern "C" uint64_t sceKernelGetTscFrequency(void);
#define VO_FLIP_QUEUE_FULL ((int32_t)0x80290012)
static uint64_t g_tsc_hz = 1596300119ull;       /* replaced by the kernel's figure */
static uint64_t g_period_ticks = 53210004ull;   /* the base frame period; measure_refresh sets it */
static uint64_t g_vblank_ticks = 26605002ull;   /* one vblank, measured */
static volatile uint32_t g_gens = 1;            /* generated frames per real frame: 1 or 2 */
static int32_t g_refresh_rc = -99;              /* sceVideoOutWaitVblank's rc during the measurement */
static uint64_t g_bp_waits = 0, g_bp_wait_ns = 0;        /* hook back-pressure */
static uint64_t g_guard_waits = 0, g_guard_timeouts = 0; /* worker per-buffer guard */
static uint64_t g_flip_retries = 0;
static int64_t g_pending_max = 0;
/* the gate */
static volatile uint64_t g_chain_gate = 0; /* the last seq whose chain is submitted (or that has none) */
/* off by default since run fg120-run2: with the GPU saturated it never opened in time (40 waits, 40 timeouts)
 * and only cost the game 12 ms per try; the directory /data/gta6-fg-gate turns it on (polled live) */
static volatile bool g_gate_on = false;
static bool g_gate_wanted = false;
/* the live generation count: /data/gta6-fg-gens0|gens1 override measure_refresh's choice (g_gens_auto) */
static uint32_t g_gens_auto = 1;
static uint64_t g_gens_changes = 0;
extern "C" void ps5vk_gta6_set_flags(VkDevice device, uint32_t flags); /* patch_driver_gta6flags.py */
static uint32_t g_driver_flags = 0;
/* the live A/B /data/gta6-fg-hidegens: the chains keep running inline, only the real frames are shown - artifacts
 * that stay come from the inline chain disturbing the game, artifacts that go are LSFG's interpolation */
static volatile bool g_hide_gens = false;
/* the frame capture: when /data/gta6-fg-capture appears, the present thread writes everything it shows for the next
 * CAPTURE_FRAMES frames (gen 1/3, gen 2/3, real - as tiled 64KB_R_X RGBA8, the display layout) to
 * /data/gta6-cap-NN-<seq>-<kind>.raw, with /data/gta6-cap-index.txt; native/tools/detile_frames.py turns them
 * into PNGs. Once per appearance of the flag (remove it and make it again for another capture). */
#define CAPTURE_FRAMES 3
static volatile int g_capture_left = 0;
static bool g_capture_flag_seen = false;
static uint64_t g_capture_index = 0;
static uint64_t g_gate_waits = 0, g_gate_wait_ns = 0, g_gate_timeouts = 0, g_gate_run = 0;
/* 8 timeouts in a row turn the gate off for 2 s, then it tries again (run fg120-run1: it timed out on the
 * first 8 frames, while the GPU was saturated, and stayed off for the rest of the session) */
static uint64_t g_gate_off_until = 0, g_gate_rearms = 0;
/* the per-buffer guard */
static uint64_t g_vo_flips = 0;                              /* flips we submitted (ok) while armed */
static int64_t g_buf_last[4] = {-1000, -1000, -1000, -1000}; /* the flip number that last showed each buffer */
static uint32_t g_rr = 0;
static uint64_t g_gen_made[3] = {0, 0, 0}; /* frames by how many generated frames they showed */

/* item 50: ONE COMMAND BUFFER PER BLOCK IN FLIGHT. ps5vk writes each dispatch's descriptor tables into the command
 * buffer's table chunks, and a reset starts the next recording at the first chunk again ("submission is
 * synchronous", ps5vk_cmd_buffer.c). An inline block is not: block k runs on the GPU after the game's frame k+1, long
 * after the worker re-recorded the single g_cmd for frame k+1 - so block k ran with block k+1's TABLES (the wrong ring
 * images for LSFG; mvcalib's slot 0 never written and its frames off by one, item 48). With a ring of CMD_RING, block
 * k's command buffer is reset only for block k + CMD_RING, after the ring waits have seen block k's marker.
 * /data/gta6-fg-onecmd goes back to the single g_cmd (the A/B, live). */
#define CMD_RING 8
static VkCommandBuffer g_cmds[CMD_RING] = {};
static bool g_cmd_ring_ok = false;
static volatile bool g_cmd_ring_on = true;
static uint64_t g_cmd_ring_switches = 0;

#if G6_MVVIEW
#include "mvview.inc" /* the motion-vector view (item 45): the game's motion/depth read through its own descriptors */
#endif
#if G6_MVFG
#include "mvfg.inc" /* motion-vector frame generation (item 51), switched live by /data/gta6-fg-mvfg */
#endif
#if G6_VR
#include "vr.inc" /* the picture in the PSVR2 headset (VR-DESIGN.md step 1), switched live by /data/gta6-fg-vr */
#endif

static int64_t vo_pending(int32_t handle)
{
    uint64_t st[16] = {0};
    if (sceVideoOutGetFlipStatus(handle, st) != 0)
        return -1;
    const int64_t p = (int32_t)(st[6] >> 32);
    if (p > g_pending_max)
        g_pending_max = p;
    return p;
}

/* a flip, retried a vblank at a time while VideoOut's queue is full */
static int32_t flip_retry(int32_t handle, int32_t index, int32_t mode, int64_t arg, int tries)
{
    int32_t rc = sceVideoOutSubmitFlip(handle, index, mode, arg);
    for (int i = 0; rc == VO_FLIP_QUEUE_FULL && i < tries; i++)
    {
        g_flip_retries++;
        (void)sceVideoOutWaitVblank(handle);
        rc = sceVideoOutSubmitFlip(handle, index, mode, arg);
    }
    return rc;
}

/* the next of our 4 buffers, once VideoOut neither shows it nor holds a flip of it. With p flips still
 * queued the one on screen is flip number (g_vo_flips - p - 1); a buffer is free once its last flip is
 * older than that. A vblank at a time, up to 16 (~133 ms at 120 Hz). */
static uint32_t take_buffer(int32_t handle)
{
    const uint32_t b = g_rr;
    g_rr = (g_rr + 1) & 3;
    for (int i = 0; i < 16; i++)
    {
        const int64_t p = vo_pending(handle);
        if (p >= 0 && g_buf_last[b] < (int64_t)g_vo_flips - p - 1)
            return b;
        if (i == 0)
            g_guard_waits++;
        (void)sceVideoOutWaitVblank(handle);
    }
    g_guard_timeouts++;
    return b;
}

/* a 4K frame copied with non-temporal stores: they bypass the CPU cache, so the GPU and the display read the
 * result with nothing flushed after, and the copy doesn't evict the game's working set. A source the GPU
 * wrote (the game's buffer, an LSFG output) has its CPU-cached lines dropped first (gpu_src): a line kept
 * from our read of the same memory frames ago would be stale (the zero-copy build's nt_copy, item 16). */
#include <immintrin.h>
extern "C" void ps5vk_flush_cpu_cache_nofence(const void *address, size_t bytes); /* the driver's, no fence */
static uint64_t g_flush_ns = 0, g_ntcopy_ns = 0, g_copies = 0;
__attribute__((target("avx2,clflushopt"))) static void frame_copy(void *dst, const void *src, size_t bytes, bool gpu_src)
{
    const uint64_t t0 = tsc();
    if (gpu_src)
    {
        /* Zen 2 non-serializing CLFLUSHOPT across the buffer, ordered once by MFENCE */
        const char *p = (const char *)((uintptr_t)src & ~(uintptr_t)63);
        const char *const end = (const char *)src + bytes;
        for (; p < end; p += 64)
            _mm_clflushopt(p);
        _mm_mfence();
    }
    const uint64_t t1 = tsc();
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    const size_t n = bytes / 128;
    for (size_t i = 0; i < n; i++, s += 128, d += 128)
    {
        _mm_prefetch((const char *)(s + 512), _MM_HINT_NTA);
        _mm_prefetch((const char *)(s + 576), _MM_HINT_NTA);
        const __m256i a = _mm256_load_si256((const __m256i *)(s));
        const __m256i b = _mm256_load_si256((const __m256i *)(s + 32));
        const __m256i c = _mm256_load_si256((const __m256i *)(s + 64));
        const __m256i e = _mm256_load_si256((const __m256i *)(s + 96));
        _mm256_stream_si256((__m256i *)(d), a);
        _mm256_stream_si256((__m256i *)(d + 32), b);
        _mm256_stream_si256((__m256i *)(d + 64), c);
        _mm256_stream_si256((__m256i *)(d + 96), e);
    }
    if (n * 128 < bytes)
        memcpy(d, s, bytes - n * 128);
    _mm_sfence();
    const uint64_t t2 = tsc();
    g_flush_ns += TSC_NS(t0, t1);
    g_ntcopy_ns += TSC_NS(t1, t2);
    g_copies++;
}

/* our buffer b, filled from src, flipped; true when VideoOut took it */
static bool show(int32_t handle, uint32_t b, const void *src, bool gpu_src, int32_t mode, int64_t arg, int tries,
                 int32_t *rc_out)
{
    frame_copy((void *)(uintptr_t)g_our_bufs[b], src, (size_t)g_buf_bytes, gpu_src);
    const int32_t rc = flip_retry(handle, (int32_t)(g_our_start + b), mode, arg, tries);
    if (rc_out)
        *rc_out = rc;
    if (rc != 0)
        return false;
    g_buf_last[b] = (int64_t)g_vo_flips;
    g_vo_flips++;
    return true;
}

/* ---- before arming: how fast is the display? (the game's handle, from m2inj's struct) ---- */
static void measure_refresh(int32_t handle)
{
    uint64_t t[10] = {0};
    int32_t rc = 0;
    for (int i = 0; i < 10; i++)
    {
        const int32_t r = sceVideoOutWaitVblank(handle);
        if (r != 0)
            rc = r;
        t[i] = tsc();
    }
    g_refresh_rc = rc;
    const uint64_t vb = (t[9] - t[1]) / 8; /* the first wait lands at a random point of a vblank */
    const double hz = vb ? (double)g_tsc_hz / (double)vb : 0.0;
    uint32_t gens = 1;
    if (rc == 0 && hz > 20.0 && hz < 300.0)
    {
        gens = hz >= 100.0 ? 2u : 1u;
        g_vblank_ticks = vb;
        g_period_ticks = vb * (gens + 1);
    }
    /* the owner can force one generated frame at 120 Hz (e.g. 60 fps base): the file's existence */
    {
        struct stat st;
        if (stat("/data/gta6-fg-x2", &st) == 0)
            gens = 1, g_period_ticks = g_vblank_ticks * 2;
    }
    g_gens = gens;
    g_gens_auto = gens;
    g_game_flip_rate = (int32_t)gens; /* the game's own rate for this base: interval gens + 1 */
    flog("/data/gta6-worker.txt",
         "refresh: handle %d wait rc 0x%08x vblank %.3f ms (%.2f Hz) -> %u generated per real frame, base %.2f fps, "
         "limiter %llu ticks, restore flip rate %d\n",
         (int)handle, (unsigned)rc, vb ? (double)vb * 1000.0 / (double)g_tsc_hz : 0.0, hz, gens,
         g_period_ticks ? (double)g_tsc_hz / (double)g_period_ticks : 0.0, (unsigned long long)g_period_ticks,
         (int)g_game_flip_rate);
}

/* ---- the owner's toggle: the directory /data/gta6-fg-off means off (native/tools/fg_toggle.py) ---- */
#define FG_OFF_FLAG "/data/gta6-fg-off"
static bool fg_wanted(void)
{
    struct stat st;
    return stat(FG_OFF_FLAG, &st) != 0;
}

/* the live switches, read with the toggle (twice a second): how many generated frames per real one
 * (gens0 = none: the game's own cost alone; gens1 = one), and the gate. A changed count retimes the
 * limiter to (gens + 1) vblanks; going from none back to some restarts LSFG's history (Reset), so it
 * never interpolates across the frames it skipped. */
static void poll_live_switches(void)
{
    struct stat st;
    uint32_t want = g_gens_auto;
    if (stat("/data/gta6-fg-gens0", &st) == 0)
        want = 0;
    else if (stat("/data/gta6-fg-gens1", &st) == 0)
        want = 1;
    if (want != g_gens)
    {
        const uint32_t was = g_gens;
        g_period_ticks = g_vblank_ticks * (want + 1);
        g_gens = want;
        g_gens_changes++;
        if (was == 0 && g_backend)
            g_backend->Reset();
        flog("/data/gta6-worker.txt", "live: %u -> %u generated per real frame (limiter %llu ticks = %.2f fps base)\n",
             was, want, (unsigned long long)g_period_ticks,
             g_period_ticks ? (double)g_tsc_hz / (double)g_period_ticks : 0.0);
    }
    /* the driver's two live switches (patch_driver_gta6flags.py): no suspend point per submission step, no
     * in-stream barrier per compute dispatch - A/B levers for the ~10 ms the game loses per frame (item 39) */
    {
        const uint32_t flags = (stat("/data/gta6-fg-nosuspend", &st) == 0 ? 1u : 0u) |
                               (stat("/data/gta6-fg-nobarrier", &st) == 0 ? 2u : 0u);
        if (flags != g_driver_flags && g_vkdevice)
        {
            ps5vk_gta6_set_flags(g_vkdevice, flags);
            flog("/data/gta6-worker.txt", "live: driver suspend points per step %s, compute barrier %s\n",
                 (flags & 1u) ? "OFF" : "on", (flags & 2u) ? "OFF" : "on");
            g_driver_flags = flags;
        }
    }
    {
        const bool cap = stat("/data/gta6-fg-capture", &st) == 0;
        if (cap && !g_capture_flag_seen)
        {
            g_capture_index = 0;
            int fd = open("/data/gta6-cap-index.txt", O_WRONLY | O_CREAT | O_TRUNC, 0777);
            if (fd >= 0)
                close(fd);
            __atomic_store_n(&g_capture_left, CAPTURE_FRAMES, __ATOMIC_RELEASE);
            flog("/data/gta6-worker.txt", "live: capture armed (%d frames)\n", CAPTURE_FRAMES);
        }
        g_capture_flag_seen = cap;
    }
    {
        const bool ring = stat("/data/gta6-fg-onecmd", &st) != 0;
        if (ring != g_cmd_ring_on)
        {
            g_cmd_ring_on = ring;
            g_cmd_ring_switches++;
            flog("/data/gta6-worker.txt", "live: %s\n",
                 ring ? "command buffer ring ON (each block keeps its own tables)"
                      : "ONE command buffer (the old way: a block runs with the next block's tables)");
        }
    }
    {
        const bool hide = stat("/data/gta6-fg-hidegens", &st) == 0;
        if (hide != g_hide_gens)
        {
            g_hide_gens = hide;
            flog("/data/gta6-worker.txt", "live: generated frames %s\n", hide ? "HIDDEN (chains still inline)" : "shown");
        }
    }
    const bool gate = stat("/data/gta6-fg-gate", &st) == 0;
    if (gate != g_gate_wanted)
    {
        g_gate_wanted = gate;
        g_gate_on = gate;
        g_gate_run = 0;
        g_gate_off_until = 0;
        flog("/data/gta6-worker.txt", "live: gate %s\n", gate ? "on" : "off");
    }
#if G6_MVVIEW
    mvview_poll();
#endif
#if G6_MVFG
    mvfg_poll();
#endif
}

/* a pause, not an error: the hook forwards the game's own flips again, the worker drains what was
 * published, the handle goes back to the game's own rate; the toggle can re-arm */
static void fg_pause(const char *why)
{
    if (g_stopped)
        return;
    g_stopped = true;
    g_pauses++;
    g_loop_end_tsc = tsc();
    if (g_handle >= 0)
        g_rate_restore_rc = sceVideoOutSetFlipRate((int32_t)g_handle, g_game_flip_rate);
    write_counters(why);
}

extern "C" uint32_t ps5vk_debug_compute_barrier(VkDevice device);

/* the pipeline's counters (the pipeline itself is further down) */
static uint64_t g_present_last_ns = 0, g_present_jobs = 0, g_torn_skips = 0;
static uint64_t g_ring_waits = 0, g_ring_wait_ns = 0, g_queue_max = 0, g_direct_frames = 0;
static bool g_present_thread_ok = false;
static void inline_counters_append(void); /* the inline pipeline's line (defined below) */
static void label_counters_append(void)
{
    inline_counters_append();
    flog("/data/gta6-lsfg-run.txt",
         "pipeline: present thread %s jobs %llu torn_skips %llu ring_waits %llu (%llu ms) queue_max %llu direct %llu "
         "last_present_us %llu | copies %llu flush_ms %llu stream_ms %llu\n",
         g_present_thread_ok ? "on" : "OFF", (unsigned long long)g_present_jobs, (unsigned long long)g_torn_skips,
         (unsigned long long)g_ring_waits, (unsigned long long)(g_ring_wait_ns / 1000000ull),
         (unsigned long long)g_queue_max, (unsigned long long)g_direct_frames,
         (unsigned long long)(g_present_last_ns / 1000), (unsigned long long)g_copies,
         (unsigned long long)(g_flush_ns / 1000000ull), (unsigned long long)(g_ntcopy_ns / 1000000ull));
    flog("/data/gta6-lsfg-run.txt",
         "multi: gens %u vblank_us %llu period_ticks %llu refresh_rc 0x%08x restore_rate %d | made by gens: 0:%llu 1:%llu "
         "2:%llu | gate %s waits %llu wait_ms %llu timeouts %llu rearms %llu | gens changes %llu\n"
         "pacing: tsc_hz %llu pending_now %lld pending_max %lld bp_waits %llu bp_wait_ms %llu guard_waits %llu "
         "guard_timeouts %llu flip_retries %llu vo_flips %llu\n"
         "label loop: state %s arms %llu pauses %llu real_fallback_flips %llu | compute_barrier %u published %llu "
         "worker_done %llu real_flips %llu (last rc %d) real_only %llu label_wait_ms %llu label_timeouts %llu "
         "fallbacks %llu label_now %u\n",
         (unsigned)g_gens, (unsigned long long)(g_vblank_ticks * 1000000ull / (g_tsc_hz ? g_tsc_hz : 1)),
         (unsigned long long)g_period_ticks, (unsigned)g_refresh_rc, (int)g_game_flip_rate,
         (unsigned long long)g_gen_made[0], (unsigned long long)g_gen_made[1], (unsigned long long)g_gen_made[2],
         g_gens < 2 ? "n/a" : (g_gate_on ? "on" : "off (cooling down)"), (unsigned long long)g_gate_waits,
         (unsigned long long)(g_gate_wait_ns / 1000000ull), (unsigned long long)g_gate_timeouts,
         (unsigned long long)g_gate_rearms, (unsigned long long)g_gens_changes,
         (unsigned long long)g_tsc_hz, (long long)(g_handle >= 0 ? vo_pending((int32_t)g_handle) : -9),
         (long long)g_pending_max, (unsigned long long)g_bp_waits, (unsigned long long)(g_bp_wait_ns / 1000000ull),
         (unsigned long long)g_guard_waits, (unsigned long long)g_guard_timeouts, (unsigned long long)g_flip_retries,
         (unsigned long long)g_vo_flips, g_fatal ? "STOPPED (error)" : g_stopped ? "off" : "ON",
         (unsigned long long)g_arms, (unsigned long long)g_pauses, (unsigned long long)g_real_fallback_flips,
         g_vkdevice ? ps5vk_debug_compute_barrier(g_vkdevice) : 9u, (unsigned long long)g_flip_seq,
         (unsigned long long)g_worker_done, (unsigned long long)g_real_flips, (int)g_last_real_rc,
         (unsigned long long)g_real_only, (unsigned long long)(g_label_wait_ns / 1000000ull),
         (unsigned long long)g_label_timeouts, (unsigned long long)g_label_fallbacks, g_label ? (unsigned)*g_label : 0u);
}

extern "C" uint32_t *sceAgcCbReleaseMem(void *buffer, uint8_t event, int16_t control, uint64_t a, int8_t b,
                                        void *c, uint32_t d, uint64_t e, uint16_t f, uint16_t g, int8_t h,
                                        int32_t i);

/* wait until the GPU has written a label >= seq (frames complete in order) */
static bool wait_label(uint32_t seq)
{
    const uint64_t t0 = tsc();
    for (uint32_t spin = 0;; spin++)
    {
        ps5vk_flush_cpu_cache((const void *)g_label, 4);
        if ((int32_t)(*g_label - seq) >= 0)
        {
            g_label_wait_ns += TSC_NS(t0, tsc());
            return true;
        }
        if (TSC_NS(t0, tsc()) > 500000000ull) /* 0.5 s: something is wrong; flip anyway */
        {
            g_label_wait_ns += TSC_NS(t0, tsc());
            g_label_timeouts++;
            return false;
        }
        if (spin < 2000)
            __asm__ volatile("pause");
        else
            usleep(100);
    }
}

/* the chain: submit, open the gate for this frame, then wait for it */
static bool submit_gate_wait(VkCommandBuffer cmd, uint64_t seq)
{
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    const VkResult r = vkQueueSubmit(g_queue, 1, &si, VK_NULL_HANDLE);
    __atomic_store_n(&g_chain_gate, seq, __ATOMIC_RELEASE);
    if (r != VK_SUCCESS)
    {
        g_last_submit_rc = (int64_t)r;
        stop_loop("vkQueueSubmit failed (chain)");
        return false;
    }
    if (vkQueueWaitIdle(g_queue) != VK_SUCCESS)
    {
        stop_loop("vkQueueWaitIdle failed (chain)");
        return false;
    }
    return true;
}

/* ---- the chain INSIDE THE GAME'S COMMAND STREAM (2026-11-28, HANDOFF item 42) ----
 * worker (frame_worker): when frame k is published it records k's chain and has the driver turn it into an inline
 *         block (ps5vk_gta6_build_inline: wait for "frame k copied", the chain, ps5vk's end packets writing the chain
 *         marker = k) - CPU only - then, when the game has rendered k (its label), copies k into LSFG's 3-frame ring
 *         and raises the copy flag to k.
 * hook    (flip_hook, frame k+1): after k+1's label it copies k's block INTO THE GAME'S DCB (space from sceAgcCbNop),
 *         so chain k runs on the GPU right after the game's frame k+1 - one chain per game frame, no ps5vk submission,
 *         no suspend point, nothing to queue behind. Copied, not called: an INDIRECT_BUFFER into the title's memory
 *         faults the GPU (ps5vk docs/M5_REFERENCE.md, B8).
 * present (present_thread): frame by frame, in order: once the hook of k+1 has taken k's block (or missed it), waits
 *         for the chain marker and shows gen 1/3, gen 2/3, real k - or k real-only when its chain did not run.
 * The GPU's wait for the copy flag sits in frame k+1's DCB, ahead of frame k+2 on the same ring, so the game cannot
 * render k+2 into the buffer being copied: no torn copies by construction. The copy flag is ALWAYS raised (even
 * after a label timeout), and a fatal stop raises it to the top, so the game's stream never waits on us forever. */
extern "C" uint32_t ps5vk_gta6_build_inline(VkCommandBuffer cmd, uint32_t *dst, uint32_t max_words,
                                            const void *wait_address, uint32_t wait_value, uint32_t *marker,
                                            uint32_t marker_value); /* patch_driver_gta6inline.py */
/* weak: if the loader could not resolve it, the address is 0 and nothing is inlined (real frames only) */
extern "C" uint32_t *sceAgcCbNop(void *cb, uint32_t dwords) __attribute__((weak));
/* the AGC command buffer's head (ps5vk_private.h, struct ps5vk_agc_command_buffer) */
struct agc_cb_head
{
    uint32_t *bottom, *top, *up, *down;
};
#define INLINE_MAX_WORDS (48u * 1024u)
enum
{
    SLOT_NONE = 0,
    SLOT_READY = 1,
    SLOT_CALLED = 2,
    SLOT_MISSED = 3
};
struct chain_slot
{
    volatile int state;
    uint64_t seq;
    uint32_t words;
    uint32_t gens; /* generated frames the chain writes (0: LSFG still building its history) */
    bool stereo;   /* vr.inc recorded the eye pairs of its frames (step 2) */
    uint8_t vr_n;      /* VR mode: the headset's frames from it (vr_plan_block), in order: numbers vr_first .. */
    bool vr_real_last; /* the last of them is the real frame */
    uint64_t vr_first;
    uint32_t buf[INLINE_MAX_WORDS];
};
static chain_slot g_slots[3];
static volatile bool g_inline_on = true;
static bool g_layout_checked = false;
static volatile uint64_t *g_copy_flag = nullptr; /* CPU-written, GPU-waited: the last frame copied into the ring */
static volatile uint32_t *g_chain_marker = nullptr; /* GPU-written: the last chain that finished */
static uint64_t g_inline_calls = 0, g_inline_misses = 0, g_inline_bad = 0, g_build_fails = 0, g_inline_words = 0;
static uint64_t g_marker_timeouts = 0, g_marker_wait_ns = 0;
static int64_t g_nop_delta = 0; /* what sceAgcCbNop moved the write pointer by, the first time */

static void raise_copy_flag(uint64_t seq)
{
    if (!g_copy_flag)
        return;
    if ((int64_t)(seq - *g_copy_flag) > 0 || seq == UINT64_C(0xfffffff0))
        *g_copy_flag = seq;
    ps5vk_flush_cpu_cache((const void *)g_copy_flag, 8);
}

/* the hook, on the game's flip thread: frame prev's block after this frame's label (`label` = that packet) */
static void inline_chain_into(void *cb, const uint32_t *label, uint64_t prev)
{
    if (!g_inline_on || prev == 0 || cb == nullptr || !sceAgcCbNop)
        return;
    chain_slot &s = g_slots[prev % 3];
    int ready = SLOT_READY;
    if (s.seq != prev || !__atomic_compare_exchange_n(&s.state, &ready, SLOT_CALLED, false, __ATOMIC_ACQ_REL,
                                                      __ATOMIC_ACQUIRE))
    {
        g_inline_misses++;
        return;
    }
    agc_cb_head *const c = (agc_cb_head *)cb;
    if (!g_layout_checked)
    {
        /* the label packet sceAgcCbReleaseMem just wrote is 8 words and ends at the write pointer */
        g_layout_checked = true;
        if (c->up != label + 8 || c->bottom > c->up || c->up > c->down)
        {
            g_inline_on = false;
            g_inline_bad++;
            __atomic_store_n(&s.state, SLOT_MISSED, __ATOMIC_RELEASE);
            return;
        }
    }
    uint32_t *const p = sceAgcCbNop(cb, s.words);
    const int64_t delta = p ? (int64_t)(c->up - p) : -1;
    if (g_nop_delta == 0)
        g_nop_delta = delta;
    if (!p || (delta != (int64_t)s.words && delta != (int64_t)s.words + 1))
    {
        /* not what this code expects of sceAgcCbNop: leave its NOP (harmless) and stop inlining */
        g_inline_on = false;
        g_inline_bad++;
        __atomic_store_n(&s.state, SLOT_MISSED, __ATOMIC_RELEASE);
        return;
    }
    memcpy(p, s.buf, (size_t)s.words * sizeof(uint32_t));
    if (delta == (int64_t)s.words + 1)
        p[s.words] = 0xffff1000u; /* a one-word type-3 NOP for the extra word */
    g_inline_calls++;
    g_inline_words += s.words;
}

static void inline_counters_append(void)
{
    flog("/data/gta6-lsfg-run.txt",
         "inline: %s cmd_ring %s (switches %llu) calls %llu misses %llu bad %llu build_fails %llu avg_words %llu "
         "nop_delta %lld | marker_wait_ms %llu marker_timeouts %llu | copy_flag %llu chain_marker %u\n",
         g_inline_on ? "on" : "OFF", g_cmd_ring_ok && g_cmd_ring_on ? "on" : "OFF",
         (unsigned long long)g_cmd_ring_switches, (unsigned long long)g_inline_calls, (unsigned long long)g_inline_misses,
         (unsigned long long)g_inline_bad, (unsigned long long)g_build_fails,
         (unsigned long long)(g_inline_calls ? g_inline_words / g_inline_calls : 0), (long long)g_nop_delta,
         (unsigned long long)(g_marker_wait_ns / 1000000ull), (unsigned long long)g_marker_timeouts,
         (unsigned long long)(g_copy_flag ? *g_copy_flag : 0), g_chain_marker ? (unsigned)*g_chain_marker : 0u);
#if G6_MVFG
    flog("/data/gta6-lsfg-run.txt",
         "mvfg: %s ready %d switches %llu blocks %llu generating %llu | stale %s blocks %llu (no new motion: menus) "
         "upscaler calls %llu, per block 0:%llu 1:%llu 2:%llu 3+:%llu | cuts %s %llu (flag %llu, fov %llu) blocks %llu\n",
         g_fg_on ? "ON" : "off (LSFG)", (int)g_fg_ready, (unsigned long long)g_fg_switches,
         (unsigned long long)g_fg_blocks, (unsigned long long)g_fg_gen_blocks, g_fg_stale_on ? "on" : "OFF",
         (unsigned long long)g_fg_stale_blocks, (unsigned long long)g_mv_calls,
         (unsigned long long)g_fg_call_hist[0], (unsigned long long)g_fg_call_hist[1],
         (unsigned long long)g_fg_call_hist[2], (unsigned long long)g_fg_call_hist[3], g_fg_cut_on ? "on" : "OFF",
         (unsigned long long)g_mv_cuts, (unsigned long long)g_mv_cuts_flag, (unsigned long long)g_mv_cuts_fov,
         (unsigned long long)g_fg_cut_blocks);
#endif
}

/* ---- presentation, in order ---- */
struct present_job
{
    label_slot f;
    uint64_t seq;
    uint32_t gens;   /* generated frames to show (0 = real only) */
    uint32_t target; /* LSFG's output set holding them */
    const void *real;
    bool real_gpu;   /* the real frame's source is GPU-written (the game's buffer): flush before the copy */
    bool stereo;     /* the block wrote this frame's eye pairs (vr.inc): the headset shows those */
    uint32_t vr_n;     /* VR mode: the block's frames for the headset, in order: numbers vr_first .. (vr.inc) */
    uint64_t vr_first;
    bool vr_real_last; /* the last of them is the real frame */
};
static volatile uint64_t g_present_done = 0;    /* the last seq fully shown */
static volatile uint64_t g_present_started = 0; /* the last seq whose chain is over (it ran, or was missed) */

/* one shown image to /data (the frame capture): its bytes as shown, tiled; and a line in the index */
static void capture_image(const void *image, uint64_t seq, const char *kind, uint32_t gens, uint32_t target)
{
    char path[96];
    snprintf(path, sizeof(path), "/data/gta6-cap-%02llu-%llu-%s.raw", (unsigned long long)g_capture_index,
             (unsigned long long)seq, kind);
    const uint64_t t0 = tsc();
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    int64_t written = -1;
    if (fd >= 0)
    {
        written = 0;
        const uint8_t *p = (const uint8_t *)image;
        size_t left = (size_t)g_buf_bytes;
        while (left > 0)
        {
            const size_t chunk = left < (4u << 20) ? left : (4u << 20);
            const ssize_t w = write(fd, p, chunk);
            if (w <= 0)
                break;
            written += w;
            p += w;
            left -= (size_t)w;
        }
        close(fd);
    }
    flog("/data/gta6-cap-index.txt", "%02llu seq %llu %s gens %u target %u bytes %lld write_ms %llu\n",
         (unsigned long long)g_capture_index, (unsigned long long)seq, kind, gens, target, (long long)written,
         (unsigned long long)(TSC_NS(t0, tsc()) / 1000000ull));
    g_capture_index++;
}

static void present_now(const present_job &j)
{
    const uint64_t t0 = tsc();
    const int32_t h = (int32_t)j.f.handle;
    uint32_t shown = 0;
    const bool capture = __atomic_load_n(&g_capture_left, __ATOMIC_ACQUIRE) > 0;
#if G6_VR
    /* in VR mode the block's frames go to the headset only, in vr_plan_block's order (vr_enqueue_block): the TV keeps
     * the game's own flips (the real frame, below) */
    const bool to_headset = j.stereo && g_vr_mode_on;
    if (to_headset)
    {
        vr_enqueue_block(j.vr_first, j.vr_n);
        shown = j.vr_n - (j.vr_real_last ? 1u : 0u);
        g_submit_ok += shown;
    }
    else
#endif
    for (uint32_t g = 0; g < j.gens; g++)
    {
        void *out = g_backend->OutputMapped(g, j.target);
        if (!out)
            break;
        const uint32_t b = take_buffer(h);
        /* a generated frame is worth 2 vblanks of retrying, no more; the output is GPU-written */
        g_submitted++;
        if (show(h, b, out, true, (int32_t)j.f.mode, (int64_t)j.f.arg, 2, nullptr))
        {
            g_submit_ok++;
            shown++;
#if G6_VR
            vr_shown((int32_t)b);
#endif
        }
        else
            g_last_rc = -1;
        if (capture) /* after show(): its copy flushed the output's CPU cache lines, so these bytes are fresh */
            capture_image(out, j.seq, g == 0 ? "gen1of3" : "gen2of3", j.gens, j.target);
    }
    g_gen_made[shown < 3 ? shown : 2]++;
    if (shown)
        g_generated++;
    else
        g_real_only++;
    if (j.real)
    {
        const uint32_t b = take_buffer(h);
        int32_t rc = 0;
        (void)show(h, b, j.real, j.real_gpu, (int32_t)j.f.mode, (int64_t)j.f.arg, 30, &rc);
#if G6_VR
        if (rc == 0 && !to_headset)
            vr_shown((int32_t)b);
#endif
        if (capture)
            capture_image(j.real, j.seq, "real", j.gens, j.target);
        g_last_real_rc = rc;
        g_real_flips++;
        if (rc != 0)
        {
            if (flip_retry(h, (int32_t)j.f.buf, (int32_t)j.f.mode, (int64_t)j.f.arg, 30) == 0)
                g_vo_flips++;
            g_real_fallback_flips++;
            stop_loop("a real flip into our buffers failed");
        }
    }
    g_present_last_ns = TSC_NS(t0, tsc());
    g_copyout_ns += g_present_last_ns;
    g_present_jobs++;
    if (capture && __atomic_sub_fetch(&g_capture_left, 1, __ATOMIC_ACQ_REL) == 0)
        flog("/data/gta6-worker.txt", "live: capture done (%llu images)\n", (unsigned long long)g_capture_index);
    __atomic_store_n(&g_present_done, j.seq, __ATOMIC_RELEASE);
}

/* the jobs the worker queues for the present thread: a frame, its ring image, and its chain slot */
struct frame_job
{
    label_slot f;
    uint64_t seq;
    uint32_t target;
    const void *frame;  /* LSFG's ring image with this frame (the real one) */
    bool chained;       /* a block was built for it (its slot holds the decision) */
};
#define FJOB_RING 8
static frame_job g_fjobs[FJOB_RING];
static volatile uint64_t g_fjobs_pushed = 0, g_fjobs_taken = 0;

static bool marker_reached(uint64_t seq)
{
    ps5vk_flush_cpu_cache((const void *)g_chain_marker, 4);
    return (int32_t)(*g_chain_marker - (uint32_t)seq) >= 0;
}

static void present_frame_job(const frame_job &j)
{
    uint32_t gens = 0;
    bool chain_ran = false; /* its marker was reached: everything in the block ran */
    bool stereo = false;    /* and wrote the eye pairs */
    uint32_t vr_n = 0;      /* VR mode: the headset's frames from it (chain_slot) */
    uint64_t vr_first = 0;
    bool vr_real_last = false;
    if (j.chained)
    {
        chain_slot &s = g_slots[j.seq % 3];
        /* the hook of seq+1 takes the block or not; with no next frame for 1.5 periods (a pause), it is missed */
        const uint64_t w0 = tsc();
        for (;;)
        {
            const int st = __atomic_load_n(&s.state, __ATOMIC_ACQUIRE);
            if (st != SLOT_READY || s.seq != j.seq)
                break;
            if (TSC_NS(w0, tsc()) > TSC_NS(0, g_period_ticks + g_period_ticks / 2))
            {
                int ready = SLOT_READY;
                if (__atomic_compare_exchange_n(&s.state, &ready, SLOT_MISSED, false, __ATOMIC_ACQ_REL,
                                                __ATOMIC_ACQUIRE))
                    g_inline_misses++;
                break;
            }
            usleep(100);
        }
        if (s.seq == j.seq && __atomic_load_n(&s.state, __ATOMIC_ACQUIRE) == SLOT_CALLED)
        {
            /* the chain runs after the game's next frame: wait for its marker (up to 300 ms) */
            const uint64_t m0 = tsc();
            bool reached = false;
#if G6_VR
            /* the chain runs right after the game's frame j.seq + 1 and its label (flip_hook): from that label to the
             * marker is the chain's own GPU time, measured when the label came during the wait */
            const auto label_at = [&j]() {
                ps5vk_flush_cpu_cache((const void *)g_label, 4);
                return (int32_t)(*g_label - (uint32_t)(j.seq + 1u)) >= 0;
            };
            const bool label_early = label_at();
            uint64_t t_label = 0;
            uint32_t iv = 0; /* its slot in g_vr_blk_iv once the label came */
#endif
            while (!(reached = marker_reached(j.seq)))
            {
#if G6_VR
                if (!t_label && !label_early && label_at())
                {
                    t_label = tsc();
                    iv = g_vr_blk_iv_n;
                    g_vr_blk_iv[iv & 7u][1] = 0; /* running */
                    g_vr_blk_iv[iv & 7u][0] = sceKernelGetProcessTime();
                    __atomic_store_n(&g_vr_blk_iv_n, iv + 1u, __ATOMIC_RELEASE);
                }
#endif
                if (TSC_NS(m0, tsc()) > 300000000ull)
                    break;
                usleep(100);
            }
            const uint64_t waited = TSC_NS(m0, tsc());
            g_marker_wait_ns += waited;
#if G6_VR
            g_vr_gpu_wait_ns += waited;
            g_vr_gpu_waits++;
            g_vr_blk_all++;
            if (t_label)
                __atomic_store_n(&g_vr_blk_iv[iv & 7u][1], sceKernelGetProcessTime(), __ATOMIC_RELEASE);
            if (reached && t_label)
            {
                const uint64_t ns = TSC_NS(t_label, tsc());
                g_vr_blk_ns_sum += ns;
                g_vr_blk_ns_n++;
                g_vr_blk_ns_max = ns > g_vr_blk_ns_max ? ns : g_vr_blk_ns_max;
            }
#endif
            chain_ran = reached;
            stereo = reached && s.stereo;
            if (stereo)
            {
                vr_real_last = s.vr_real_last;
                vr_n = s.vr_n;
                vr_first = s.vr_first;
                if (g_hide_gens) /* the A/B: the real frame only */
                {
                    vr_first += vr_n ? vr_n - 1u : 0u;
                    vr_n = vr_real_last ? 1u : 0u;
                }
            }
            if (reached)
                gens = g_hide_gens ? 0 : s.gens; /* the A/B: chains still run in the game's stream, real frames only */
            else
                g_marker_timeouts++;
        }
    }
    /* this frame's chain is over (it ran, or it was missed): the worker may copy into the ring image it read */
    __atomic_store_n(&g_present_started, j.seq, __ATOMIC_RELEASE);
#if G6_MVVIEW
    /* the calibration copies this frame's ring image BEFORE it is presented: once it is, the worker may refill it */
    cal_after_present(j.seq, chain_ran, j.frame);
#endif
    present_now(present_job{j.f, j.seq, gens, j.target, j.frame, false, stereo, vr_n, vr_first, vr_real_last});
#if G6_MVVIEW
    /* after the frame is on screen; the save itself runs on mvview's writer thread */
    mvview_after_chain(j.seq, chain_ran, j.chained,
                       j.chained ? __atomic_load_n(&g_slots[j.seq % 3].state, __ATOMIC_ACQUIRE) : -1, g_inline_misses);
#endif
}

static void *present_thread(void *arg)
{
    (void)arg;
    for (;;)
    {
        const uint64_t taken = g_fjobs_taken;
        if (taken == __atomic_load_n(&g_fjobs_pushed, __ATOMIC_ACQUIRE))
        {
            usleep(100);
            continue;
        }
        const frame_job j = g_fjobs[taken % FJOB_RING];
        present_frame_job(j);
        __atomic_store_n(&g_fjobs_taken, taken + 1, __ATOMIC_RELEASE);
    }
    return nullptr;
}

/* everything queued has reached the screen */
static void drain_presents(void)
{
    while (__atomic_load_n(&g_fjobs_taken, __ATOMIC_ACQUIRE) != __atomic_load_n(&g_fjobs_pushed, __ATOMIC_ACQUIRE))
        usleep(100);
}

alignas(0x4000) static uint8_t g_present_stack[512u * 1024u];
static void start_present_thread(void)
{
    pthread_attr_t attr;
    pthread_t th = {};
    int rc_set = -99, rc_create = -99;
    if (pthread_attr_init(&attr) == 0)
    {
        rc_set = pthread_attr_setstack(&attr, g_present_stack, sizeof(g_present_stack));
        if (rc_set == 0)
            rc_create = pthread_create(&th, &attr, present_thread, nullptr);
        pthread_attr_destroy(&attr);
    }
    g_present_thread_ok = rc_create == 0;
    {
        /* item 50: the command buffer ring */
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = g_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = CMD_RING;
        const VkResult r = g_vkdevice && g_pool ? vkAllocateCommandBuffers(g_vkdevice, &ai, g_cmds) : VK_ERROR_UNKNOWN;
        g_cmd_ring_ok = r == VK_SUCCESS;
        flog("/data/gta6-worker.txt", "inline: command buffer ring of %d -> %d (%s)\n", CMD_RING, (int)r,
             g_cmd_ring_ok ? "each block keeps its own tables" : "single command buffer");
    }
    /* the copy flag and the chain marker share the frame label's GPU-visible page (zeroed at allocation) */
    g_copy_flag = (volatile uint64_t *)((volatile uint8_t *)g_label + 64);
    g_chain_marker = (volatile uint32_t *)((volatile uint8_t *)g_label + 128);
    flog("/data/gta6-worker.txt", "inline: present thread setstack %d create %d; copy flag %p, chain marker %p\n",
         rc_set, rc_create, (void *)g_copy_flag, (void *)g_chain_marker);
}

/* a frame shown straight from the game's buffer, after everything before it (the first frame after arming, gens 0) */
static void direct_frame(const label_slot &f, uint64_t seq)
{
    drain_presents();
    if (f.label)
        (void)wait_label(f.label);
    raise_copy_flag(seq);
    const void *src = (const void *)(uintptr_t)game_buf(f.buf);
    g_direct_frames++;
    __atomic_store_n(&g_present_started, seq, __ATOMIC_RELEASE);
    present_now(present_job{f, seq, 0, 0, src, true, false});
}

static void queue_frame_job(const frame_job &j)
{
    if (!g_present_thread_ok)
    {
        present_frame_job(j);
        return;
    }
    while (__atomic_load_n(&g_fjobs_pushed, __ATOMIC_ACQUIRE) - __atomic_load_n(&g_fjobs_taken, __ATOMIC_ACQUIRE) >=
           FJOB_RING)
        usleep(100);
    g_fjobs[g_fjobs_pushed % FJOB_RING] = j;
    __atomic_store_n(&g_fjobs_pushed, g_fjobs_pushed + 1, __ATOMIC_RELEASE);
    const uint64_t depth = g_fjobs_pushed - __atomic_load_n(&g_fjobs_taken, __ATOMIC_ACQUIRE);
    if (depth > g_queue_max)
        g_queue_max = depth;
}

static void worker_frame(const label_slot &f, uint64_t seq, bool first)
{
    g_flips++;
    const int32_t h = (int32_t)f.handle;
    if (!g_stopped)
    {
        /* every vblank on the handle while we run (the hook holds the game at its base rate) */
        g_handle = (int64_t)h;
        g_rate_rc = sceVideoOutSetFlipRate(h, 0);
        g_rate_calls++;
    }
    const uint32_t gens = g_gens;
    const void *src = (const void *)(uintptr_t)game_buf(f.buf);
    /* run 230716: the first frame after arming goes out real-only, straight; LSFG starts its history over */
    if (first || gens == 0 || !g_inline_on || !sceAgcCbNop || !src || !g_backend->FrameMapped() || !g_copy_flag)
    {
        g_slots[seq % 3].state = SLOT_NONE;
        direct_frame(f, seq);
        if (first && g_backend)
            g_backend->Reset();
        return;
    }

    /* 1. the chain, recorded and built into this frame's slot AT ONCE: it touches no pixels, so it waits for
     *    nothing - the block is ready long before the hook of seq+1 looks for it (waiting here first, for the ring
     *    image, made the hook miss blocks whenever the GPU was busy: 116 of 720 at flow 1.0). The block slot was
     *    seq-3's, copied into the game's DCB at hook seq-2. */
    chain_slot &s = g_slots[seq % 3];
    __atomic_store_n(&s.state, SLOT_NONE, __ATOMIC_RELEASE);
    void *frame = g_backend->FrameMapped(); /* this frame's ring image, before Record moves on */
    const uint32_t target = (uint32_t)(seq & 1);
    bool built = false;
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    /* item 50: this block's own command buffer, so its tables outlive the next recordings until it has run */
    VkCommandBuffer const cmd = g_cmd_ring_ok && g_cmd_ring_on ? g_cmds[seq % CMD_RING] : g_cmd;
    if (vkResetCommandBuffer(cmd, 0) == VK_SUCCESS && vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS)
    {
        uint32_t round_gens = gens; /* the generated frames the block writes into the output set */
        uint8_t vr_n = 0;
        uint64_t vr_first = 0;
        bool vr_real_last = false;
#if G6_MVFG && G6_VR
        /* VR mode: the frames this block gives the headset, on its refresh grid (vr_plan_block): up to two from the
         * generator's round, a third from a second round, or the real frame */
        const bool vr = g_fg_on && vr_active();
        const vr_plan plan = vr ? vr_plan_block(tsc()) : vr_plan{};
        float tg[3] = {0.0f, 0.0f, 0.0f};
        uint32_t ngen = 0;
        for (uint32_t i = 0; i < plan.n; i++)
            if (plan.t[i] < 1.0f)
                tg[ngen++] = plan.t[i];
        if (vr)
            round_gens = ngen >= 2u ? 2u : 1u; /* none planned: one, unshown (the round's snapshot runs regardless) */
        const float t0 = vr ? (ngen ? tg[0] : 0.5f) : (round_gens == 2u ? 1.0f / 3.0f : 0.5f);
        const float t1 = vr && ngen > 1u ? tg[1] : 2.0f / 3.0f;
        if (vr)
            vr_block_head(seq, f.near_bits, f.cam_latest); /* step 3: before the generator, which takes the head's turn out */
        else
            g_fg_head.on = false;
        g_fg_stab_on = vr && g_vr_steady < 1.0f; /* the eye pairs' depth, steadied over frames (mvfg.comp PASS 1) */
        g_fg_stab_new = g_vr_steady;
        g_fg_stab_hold = g_vr_hold;
#elif G6_MVFG
        const float t0 = gens == 2u ? 1.0f / 3.0f : 0.5f, t1 = 2.0f / 3.0f;
#endif
#if G6_MVFG
        /* item 51: the motion-vector generator in place of LSFG's chain, on the same ring and output images */
        const bool has_gens =
            g_fg_on ? mvfg_record(cmd, seq, round_gens, target, t0, t1) : g_backend->Record(cmd, gens, target);
#if G6_VR
        /* step 2: the eye pairs of the planned frames, from the generator's depth, in their order: the generated ones
         * before the second round overwrites output 0 */
        bool stereo = false;
        if (vr && has_gens && vr_record_begin(seq))
        {
            stereo = true;
            uint32_t gi = 0;
            /* frozen (vr.inc VR_FREEZE_FLAG): a headset block without pairs - none queued, no slot written - so the VR
             * thread keeps showing the last pair with its own pose */
            for (uint32_t i = 0; i < plan.n && !g_vr_freeze; i++)
            {
                uint64_t f;
                if (plan.t[i] >= 1.0f)
                {
                    f = vr_record_pair(cmd, target, -1, 1.0f);
                    vr_real_last = true;
                }
                else if (g_hide_gens)
                    continue; /* the A/B shows the real frame only (present thread): its pair is all there is to draw */
                else if (gi < 2u)
                    f = vr_record_pair(cmd, target, (int)gi++, plan.t[i]);
                else if (mvfg_record_extra(cmd, seq, target, plan.t[i]))
                    f = vr_record_pair(cmd, target, 0, plan.t[i]);
                else
                    continue;
                if (vr_n++ == 0)
                    vr_first = f;
            }
        }
#else
        const bool stereo = false;
#endif
#else
        const bool has_gens = g_backend->Record(cmd, gens, target);
        const bool stereo = false;
#endif
#if G6_MVVIEW
        mvview_record(cmd, seq, g_inline_misses); /* a capture's one dispatch, after the chain, in the same block */
#endif
        if (vkEndCommandBuffer(cmd) == VK_SUCCESS)
        {
            const uint32_t n = ps5vk_gta6_build_inline(cmd, s.buf, INLINE_MAX_WORDS, (const void *)g_copy_flag,
                                                       (uint32_t)seq, (uint32_t *)g_chain_marker, (uint32_t)seq);
            if (n != 0)
            {
                s.seq = seq;
                s.words = n;
                s.gens = has_gens ? round_gens : 0;
                s.stereo = stereo;
                s.vr_n = vr_n;
                s.vr_first = vr_first;
                s.vr_real_last = vr_real_last;
                __atomic_store_n(&s.state, SLOT_READY, __ATOMIC_RELEASE);
                built = true;
                if (g_flips < 8)
                    flog("/data/gta6-worker.txt", "inline: frame %llu block %u words (gens %u)\n",
                         (unsigned long long)seq, n, s.gens);
            }
            else
                g_build_fails++;
        }
    }

    /* 2. the game rendered it: into the ring - this frame's ring image was frame seq-3's, so chain seq-2 (which
     *    samples it) must be over and present seq-3 (which shows it) done (normally long since) */
    if (f.label)
        (void)wait_label(f.label);
    const uint64_t w0 = tsc();
    bool waited = false;
    while ((int64_t)(__atomic_load_n(&g_present_started, __ATOMIC_ACQUIRE) - (seq - 2)) < 0 ||
           (int64_t)(__atomic_load_n(&g_present_done, __ATOMIC_ACQUIRE) - (seq - 3)) < 0)
    {
        waited = true;
        if (TSC_NS(w0, tsc()) > 500000000ull)
            break; /* something is stuck: carry on (counted) */
        usleep(100);
    }
    const uint64_t w1 = tsc();
    if (waited)
    {
        g_ring_waits++;
        g_ring_wait_ns += TSC_NS(w0, w1);
    }
    const uint64_t t0 = tsc();
    frame_copy(frame, src, (size_t)g_buf_bytes, true);
    const uint64_t t1 = tsc();
    g_copyin_ns += TSC_NS(t0, t1);

    /* 3. the flag the GPU waits for. This frame's chain writes LSFG's output set seq & 1, which present seq-2 reads:
     *    normally shown long ago; if the presentation lags, hold the GPU (at most 30 ms) rather than let the chain
     *    write over a frame being shown */
    {
        const uint64_t o0 = tsc();
        while ((int64_t)(__atomic_load_n(&g_present_done, __ATOMIC_ACQUIRE) - (seq - 2)) < 0 &&
               TSC_NS(o0, tsc()) < 30000000ull)
            usleep(100);
    }
    raise_copy_flag(seq);

    /* 4. to the present thread */
    queue_frame_job(frame_job{f, seq, target, frame, built});

    if (g_flips <= 60 || (g_flips % 600) == 0)
        flog("/data/gta6-timing.txt",
             "frame %llu gens %u built %d: ring-wait %llu us, copyin %llu us | inline calls %llu misses %llu bad %llu "
             "build fails %llu avg words %llu | marker wait %llu ms timeouts %llu | queue max %llu shown %llu real-only "
             "%llu\n",
             (unsigned long long)g_flips, gens, built ? 1 : 0, (unsigned long long)(waited ? TSC_NS(w0, w1) / 1000 : 0),
             (unsigned long long)(TSC_NS(t0, t1) / 1000), (unsigned long long)g_inline_calls,
             (unsigned long long)g_inline_misses, (unsigned long long)g_inline_bad, (unsigned long long)g_build_fails,
             (unsigned long long)(g_inline_calls ? g_inline_words / g_inline_calls : 0),
             (unsigned long long)(g_marker_wait_ns / 1000000ull), (unsigned long long)g_marker_timeouts,
             (unsigned long long)g_queue_max, (unsigned long long)g_present_done, (unsigned long long)g_real_only);
    if ((g_flips % 120) == 0)
        write_counters("running");
    if (!g_stopped && g_burst_left > 0 && --g_burst_left == 0)
        stop_loop("burst complete");
}

typedef uint64_t (*fn6)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
static uint64_t flip_hook(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    if (g_loop_ready && !g_stopped)
    {
        /* our base-rate lock (the handle's flip rate is every vblank while the loop runs) */
        const uint64_t now = tsc();
        if (g_loop_start_tsc == 0)
            g_loop_start_tsc = now;
        if (g_last_flip_tsc != 0)
        {
#if G6_VR
            /* VR mode: the headset's rate / 3, on the VR port's vblank grid (vr.inc, vr_game_due) */
            const uint64_t due = g_vr_game_period ? vr_game_due(g_last_flip_tsc) : g_last_flip_tsc + g_period_ticks;
#else
            const uint64_t due = g_last_flip_tsc + g_period_ticks;
#endif
            if (now < due)
            {
                for (;;)
                {
                    const uint64_t t = tsc();
                    if (t >= due)
                        break;
                    const uint64_t left_ns = TSC_NS(t, due);
                    if (left_ns > 1500000ull)
                        usleep((unsigned)((left_ns - 1000000ull) / 1000ull));
                    else
                        __asm__ volatile("pause");
                }
                g_limit_wait_ns += TSC_NS(now, tsc());
                g_limited++;
                g_last_flip_tsc = due;
            }
            else
                g_last_flip_tsc = now;
        }
        else
            g_last_flip_tsc = now;

        /* back-pressure from the display: while VideoOut still holds more than one frame's flips */
        {
            const int64_t limit = (int64_t)g_gens + 1;
            const uint64_t w0 = tsc();
            int64_t p = vo_pending((int32_t)b);
            int spins = 0;
            while (p > limit && spins < 200)
            {
                usleep(500);
                p = vo_pending((int32_t)b);
                spins++;
            }
            if (spins)
            {
                g_bp_waits++;
                g_bp_wait_ns += TSC_NS(w0, tsc());
            }
        }
        /* the gate: this frame's DCB goes to the GPU when we return, so hold it until the previous frame's
         * chain is queued - at most 12 ms; 8 timeouts in a row turn it off for 2 s */
        if (!g_gate_on && g_gate_off_until != 0 && tsc() >= g_gate_off_until)
        {
            g_gate_on = true;
            g_gate_run = 0;
            g_gate_rearms++;
        }
        if (g_gens >= 2 && g_gate_on && g_flip_seq != 0)
        {
            const uint64_t want = g_flip_seq;
            if ((int64_t)(__atomic_load_n(&g_chain_gate, __ATOMIC_ACQUIRE) - want) < 0)
            {
                const uint64_t w0 = tsc();
                bool opened = false;
                g_gate_waits++;
                for (;;)
                {
                    if ((int64_t)(__atomic_load_n(&g_chain_gate, __ATOMIC_ACQUIRE) - want) >= 0)
                    {
                        opened = true;
                        break;
                    }
                    if (TSC_NS(w0, tsc()) > 12000000ull || g_stopped)
                        break;
                    __asm__ volatile("pause");
                }
                g_gate_wait_ns += TSC_NS(w0, tsc());
                if (opened)
                    g_gate_run = 0;
                else
                {
                    g_gate_timeouts++;
                    if (++g_gate_run >= 8)
                    {
                        g_gate_on = false;
                        g_gate_off_until = tsc() + 2ull * g_tsc_hz;
                    }
                }
            }
        }
        /* the loop can stop during the waits above; a frame published after the worker has exited would
         * lose its flip - so check again, and let the game flip it itself */
        if (g_stopped)
            return ((fn6)g_orig_setflip)(a, b, c, d, e, f);
        /* the label instead of the flip, unless the worker is too far behind to take more */
        const uint64_t n = g_flip_seq + 1;
        if (n - g_worker_done < FLIP_RING - 2)
        {
            uint32_t *const flush = sceAgcCbReleaseMem((void *)a, 45, 12, 1, 0, nullptr, 0, 0, 0, 1, 0, 0);
            uint32_t *const done = flush ? sceAgcCbReleaseMem((void *)a, 40, 0x30c, 0, 0, (void *)g_label, 1,
                                                              (uint64_t)(uint32_t)n, 0, 0, 0, 0)
                                         : nullptr;
            if (done)
            {
                /* frame n-1's chain, inline in the game's DCB after frame n's label (item 42) */
                inline_chain_into((void *)a, done, g_flip_seq);
                label_slot *const slot = &g_lslots[n % FLIP_RING];
                slot->handle = b;
                slot->buf = c;
                slot->mode = d;
                slot->arg = e;
                slot->label = (uint32_t)n;
#if G6_VR
                slot->near_bits = (uint32_t)g_mv_in[8]; /* the tag of the camera this frame was drawn from (vr.inc) */
                slot->cam_latest = __atomic_load_n(&g_vr_cam_seq, __ATOMIC_RELAXED);
#endif
#if G6_MVVIEW
                mvview_on_flip(n); /* frame n's inputs (its apply ran earlier in this frame), for the calibration */
#endif
                __atomic_store_n(&g_flip_seq, n, __ATOMIC_RELEASE);
                g_hook_calls++;
                return (uint64_t)(uintptr_t)done;
            }
        }
        g_label_fallbacks++;
        if (n - g_worker_done >= FLIP_RING - 2)
            fg_pause("worker too far behind");
        else
            stop_loop("AGC refused the label");
    }
    return ((fn6)g_orig_setflip)(a, b, c, d, e, f);
}

/* the frame worker: every published frame, in order (each one's flip is ours to do) - it records, builds and copies;
 * the hook puts the chains into the game's stream and the present thread shows the frames (the block above) */
static void *frame_worker(void *arg)
{
    (void)arg;
    uint64_t done = __atomic_load_n(&g_flip_seq, __ATOMIC_ACQUIRE);
    g_worker_done = done;
    __atomic_store_n(&g_chain_gate, done, __ATOMIC_RELEASE);
    __atomic_store_n(&g_present_done, done, __ATOMIC_RELEASE);
    __atomic_store_n(&g_present_started, done, __ATOMIC_RELEASE);
    /* run 230716: the first frame after arming goes real-only (the game's own buffer leaves the screen) */
    bool first = true;
    bool want = true;
    uint64_t next_poll = 0;
    uint64_t idle_since = 0;
    for (;;)
    {
        const uint64_t now = tsc();
        if (now >= next_poll)
        {
            want = fg_wanted();
            poll_live_switches();
            next_poll = now + NS_TO_TSC(500000000ull);
        }
        if (g_fatal)
            raise_copy_flag(UINT64_C(0xfffffff0)); /* an error stop: no chain in the game's stream may wait on us */
        const uint64_t s = __atomic_load_n(&g_flip_seq, __ATOMIC_ACQUIRE);
        if (s != done)
        {
            idle_since = 0;
            const uint64_t next = done + 1;
            const label_slot slot = g_lslots[next % FLIP_RING];
            worker_frame(slot, next, first || g_stopped);
            first = false;
            done = next;
            g_worker_done = done;
            continue;
        }
        if (!g_stopped)
        {
            if (!want)
                fg_pause("toggled off");
            usleep(250);
            continue;
        }
        drain_presents(); /* paused or stopped: everything queued reaches the screen */
        if (want && !g_fatal)
        {
            if (idle_since == 0)
                idle_since = tsc();
            else if (TSC_NS(idle_since, tsc()) > 100000000ull)
            {
                first = true;
                g_last_flip_tsc = 0;
                g_loop_end_tsc = 0;
                g_arms++;
                g_stopped = false;
                idle_since = 0;
                write_counters("armed (toggle on)");
            }
            usleep(1000);
            continue;
        }
        idle_since = 0;
        usleep(20000);
    }
    return nullptr;
}
