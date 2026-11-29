/* loop_label_multi.inc - the frame loop with 1 or 2 generated frames per real frame (2026-11-28, "40->120").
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
static uint64_t g_gate_waits = 0, g_gate_wait_ns = 0, g_gate_timeouts = 0, g_gate_run = 0;
/* 8 timeouts in a row turn the gate off for 2 s, then it tries again (run fg120-run1: it timed out on the
 * first 8 frames, while the GPU was saturated, and stayed off for the rest of the session) */
static uint64_t g_gate_off_until = 0, g_gate_rearms = 0;
/* the per-buffer guard */
static uint64_t g_vo_flips = 0;                              /* flips we submitted (ok) while armed */
static int64_t g_buf_last[4] = {-1000, -1000, -1000, -1000}; /* the flip number that last showed each buffer */
static uint32_t g_rr = 0;
static uint64_t g_gen_made[3] = {0, 0, 0}; /* frames by how many generated frames they showed */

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
__attribute__((target("avx2"))) static void frame_copy(void *dst, const void *src, size_t bytes, bool gpu_src)
{
    const uint64_t t0 = tsc();
    if (gpu_src)
    {
        ps5vk_flush_cpu_cache_nofence(src, bytes);
        _mm_mfence();
    }
    const uint64_t t1 = tsc();
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    const size_t n = bytes / 128;
    for (size_t i = 0; i < n; i++, s += 128, d += 128)
    {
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
    const bool gate = stat("/data/gta6-fg-gate", &st) == 0;
    if (gate != g_gate_wanted)
    {
        g_gate_wanted = gate;
        g_gate_on = gate;
        g_gate_run = 0;
        g_gate_off_until = 0;
        flog("/data/gta6-worker.txt", "live: gate %s\n", gate ? "on" : "off");
    }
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
static void label_counters_append(void)
{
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

/* ---- the pipeline, three threads (2026-11-28, HANDOFF item 41) ----
 * worker  (frame_worker): for each published frame k, in order: record its chain (2 command buffers), wait for its
 *          label, stream-copy it into LSFG's 3-frame ring AT ONCE (patch_lsfg_ring3.py), queue the job.
 * submit  (submit_thread): the chains go to the GPU one after another - ps5vk's submit is synchronous, so it blocks
 *          here, not in the worker - then frame k's presentation goes to the present thread.
 * present (present_thread): gen 1/3, gen 2/3 (or gen 1/2), then the real frame, one vblank each.
 * Frame k's ring slot was frame k-3's: the worker waits for chain k-2 (it samples k-3) and for present k-3 (it shows
 * it). Chain k writes LSFG's output set k & 1, which present k-2 read: the submit thread posts present k-1 only after
 * present k-2 finished, and submits chain k after that. Nothing is skipped to catch up: a frame whose copy came too
 * late (the game had already published k+2) is still chained, so LSFG's history stays whole, but shown real-only.
 * Item 40's two-thread version copied each frame only after the previous chain returned - a frame behind the game,
 * so 1/3 of the frames were torn skips. */
struct present_job
{
    label_slot f;
    uint64_t seq;
    uint32_t gens;   /* generated frames to show (0 = real only) */
    uint32_t target; /* LSFG's output set holding them */
    const void *real;
    bool real_gpu;   /* the real frame's source is GPU-written (the game's buffer): flush before the copy */
};
static present_job g_pj;                      /* the job handed to the present thread */
static volatile int g_pj_state = 0;           /* 0 idle, 1 posted, 2 running */
static volatile uint64_t g_present_done = 0;  /* the last seq fully shown */

static void present_now(const present_job &j)
{
    const uint64_t t0 = tsc();
    const int32_t h = (int32_t)j.f.handle;
    uint32_t shown = 0;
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
        }
        else
            g_last_rc = -1;
    }
    g_gen_made[shown < 3 ? shown : 2]++;
    if (j.real)
    {
        const uint32_t b = take_buffer(h);
        int32_t rc = 0;
        /* the real frame must reach the screen: retry up to 30 vblanks */
        (void)show(h, b, j.real, j.real_gpu, (int32_t)j.f.mode, (int64_t)j.f.arg, 30, &rc);
        g_last_real_rc = rc;
        g_real_flips++;
        if (rc != 0)
        {
            /* our buffers refused (e.g. the game re-registered): its own buffer for this frame, and stop */
            if (flip_retry(h, (int32_t)j.f.buf, (int32_t)j.f.mode, (int64_t)j.f.arg, 30) == 0)
                g_vo_flips++;
            g_real_fallback_flips++;
            stop_loop("a real flip into our buffers failed");
        }
    }
    g_present_last_ns = TSC_NS(t0, tsc());
    g_copyout_ns += g_present_last_ns;
    g_present_jobs++;
    __atomic_store_n(&g_present_done, j.seq, __ATOMIC_RELEASE);
}

static void *present_thread(void *arg)
{
    (void)arg;
    for (;;)
    {
        if (__atomic_load_n(&g_pj_state, __ATOMIC_ACQUIRE) == 1)
        {
            __atomic_store_n(&g_pj_state, 2, __ATOMIC_RELAXED);
            present_now(g_pj);
            __atomic_store_n(&g_pj_state, 0, __ATOMIC_RELEASE);
            continue;
        }
        usleep(200);
    }
    return nullptr;
}

static void present_wait(void)
{
    while (__atomic_load_n(&g_pj_state, __ATOMIC_ACQUIRE) != 0)
        usleep(50);
}

static void present_post(const present_job &j)
{
    present_wait();
    if (!g_present_thread_ok)
    {
        present_now(j); /* no present thread: no overlap, same order */
        return;
    }
    g_pj = j;
    __atomic_store_n(&g_pj_state, 1, __ATOMIC_RELEASE);
}

/* ---- the chain jobs: worker -> submit thread ---- */
struct chain_job
{
    label_slot f;
    uint64_t seq;
    uint32_t gens;
    uint32_t target; /* LSFG's output set (seq & 1) */
    uint32_t cmd;    /* g_cmds index (seq & 1) */
    bool recorded;   /* Record ran: the command buffer must go to the GPU (LSFG's history) */
    bool has_gens;   /* Record made generated frames */
    bool torn;       /* the copy came after the game published seq + 2: show real only */
    void *frame;     /* LSFG's ring image holding this frame (the real one) */
};
#define JOB_RING 8
static chain_job g_jobs[JOB_RING];
static volatile uint64_t g_jobs_pushed = 0, g_jobs_taken = 0;
static volatile uint64_t g_chain_done = 0; /* the last seq whose chain finished (or that had none) */
static bool g_submit_thread_ok = false;
static VkCommandBuffer g_cmds[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};

static void run_job(const chain_job &j)
{
    bool made = false;
    if (j.recorded)
    {
        const bool ok = submit_gate_wait(g_cmds[j.cmd], j.seq);
        made = ok && j.has_gens && !j.torn;
    }
    else
        __atomic_store_n(&g_chain_gate, j.seq, __ATOMIC_RELEASE);
    __atomic_store_n(&g_chain_done, j.seq, __ATOMIC_RELEASE);
    if (made)
        g_generated++;
    else
        g_real_only++;
    /* the real frame from the ring: our streamed copy (nothing of it in the CPU cache) */
    present_post(present_job{j.f, j.seq, made ? j.gens : 0, j.target, j.frame, false});
}

static void *submit_thread(void *arg)
{
    (void)arg;
    for (;;)
    {
        const uint64_t taken = g_jobs_taken;
        if (taken == __atomic_load_n(&g_jobs_pushed, __ATOMIC_ACQUIRE))
        {
            usleep(100);
            continue;
        }
        const chain_job j = g_jobs[taken % JOB_RING];
        run_job(j);
        __atomic_store_n(&g_jobs_taken, taken + 1, __ATOMIC_RELEASE);
    }
    return nullptr;
}

/* everything queued has gone to the GPU and to the screen */
static void drain_pipeline(void)
{
    while (__atomic_load_n(&g_jobs_taken, __ATOMIC_ACQUIRE) != __atomic_load_n(&g_jobs_pushed, __ATOMIC_ACQUIRE))
        usleep(100);
    present_wait();
}

/* the two threads: small static stacks in the module's image (neither needs much) */
alignas(0x4000) static uint8_t g_present_stack[512u * 1024u];
alignas(0x4000) static uint8_t g_submit_stack[512u * 1024u];
static bool start_thread(uint8_t *stack, size_t bytes, void *(*fn)(void *), const char *name)
{
    pthread_attr_t attr;
    pthread_t th = {};
    int rc_set = -99, rc_create = -99;
    if (pthread_attr_init(&attr) == 0)
    {
        rc_set = pthread_attr_setstack(&attr, stack, bytes);
        if (rc_set == 0)
            rc_create = pthread_create(&th, &attr, fn, nullptr);
        pthread_attr_destroy(&attr);
    }
    flog("/data/gta6-worker.txt", "%s thread: setstack %d create %d\n", name, rc_set, rc_create);
    return rc_create == 0;
}
static void start_present_thread(void)
{
    g_present_thread_ok = start_thread(g_present_stack, sizeof(g_present_stack), present_thread, "present");
    g_submit_thread_ok = start_thread(g_submit_stack, sizeof(g_submit_stack), submit_thread, "submit");
    flog("/data/gta6-worker.txt", "pipeline: %s\n",
         g_present_thread_ok && g_submit_thread_ok ? "three threads"
                                                   : "missing a thread: the worker does that part itself");
}

/* a frame shown straight from the game's buffer, after everything before it (gens 0, the first frame after arming) */
static void direct_frame(const label_slot &f, uint64_t seq)
{
    drain_pipeline();
    if (f.label)
        (void)wait_label(f.label);
    const void *src = (const void *)(uintptr_t)game_buf(f.buf);
    __atomic_store_n(&g_chain_gate, seq, __ATOMIC_RELEASE);
    __atomic_store_n(&g_chain_done, seq, __ATOMIC_RELEASE);
    g_real_only++;
    g_direct_frames++;
    present_now(present_job{f, seq, 0, 0, src, true});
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
    /* run 230716: the first frame after arming goes out real-only, straight (the game's buffer leaves the screen);
     * LSFG starts its history over from the next one */
    if (first || gens == 0 || !src || !g_backend->FrameMapped() || !g_cmds[0] || !g_cmds[1])
    {
        direct_frame(f, seq);
        if (first && g_backend)
            g_backend->Reset();
        return;
    }

    /* 1. this frame's ring slot (frame seq-3's) and command buffer (chain seq-2's) are free */
    const uint64_t w0 = tsc();
    bool waited = false;
    while ((int64_t)(__atomic_load_n(&g_chain_done, __ATOMIC_ACQUIRE) - (seq - 2)) < 0 ||
           (int64_t)(__atomic_load_n(&g_present_done, __ATOMIC_ACQUIRE) - (seq - 3)) < 0)
    {
        waited = true;
        if (TSC_NS(w0, tsc()) > 500000000ull)
            break; /* something is stuck: carry on (counted as a long ring wait) */
        usleep(100);
    }
    const uint64_t w1 = tsc();
    if (waited)
    {
        g_ring_waits++;
        g_ring_wait_ns += TSC_NS(w0, w1);
    }

    /* 2. record the chain into command buffer seq & 1, output set seq & 1 (it touches no pixels) */
    void *frame = g_backend->FrameMapped(); /* this frame's ring image, before Record moves on */
    const uint32_t ci = (uint32_t)(seq & 1);
    bool recorded = false, has_gens = false;
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    if (vkResetCommandBuffer(g_cmds[ci], 0) == VK_SUCCESS && vkBeginCommandBuffer(g_cmds[ci], &bi) == VK_SUCCESS)
    {
        has_gens = g_backend->Record(g_cmds[ci], gens, ci);
        recorded = true;
        const VkResult end_rc = vkEndCommandBuffer(g_cmds[ci]);
        if (end_rc != VK_SUCCESS)
        {
            g_last_submit_rc = (int64_t)end_rc;
            stop_loop("vkEndCommandBuffer failed");
            recorded = false;
        }
    }
    else
        stop_loop("command buffer reset/begin failed");

    /* 3. the game rendered it: copy it into the ring at once */
    if (f.label)
        (void)wait_label(f.label);
    const uint64_t t0 = tsc();
    frame_copy(frame, src, (size_t)g_buf_bytes, true);
    const uint64_t t1 = tsc();
    const bool torn = __atomic_load_n(&g_flip_seq, __ATOMIC_ACQUIRE) - seq >= 2;
    if (torn)
        g_torn_skips++;

    /* 4. to the submit thread (it chains, then hands the frame to the present thread) */
    const chain_job job{f, seq, gens, ci, ci, recorded, has_gens, torn, frame};
    if (!g_submit_thread_ok)
        run_job(job);
    else
    {
        while (__atomic_load_n(&g_jobs_pushed, __ATOMIC_ACQUIRE) - __atomic_load_n(&g_jobs_taken, __ATOMIC_ACQUIRE) >=
               JOB_RING)
            usleep(100);
        g_jobs[g_jobs_pushed % JOB_RING] = job;
        __atomic_store_n(&g_jobs_pushed, g_jobs_pushed + 1, __ATOMIC_RELEASE);
        const uint64_t depth = g_jobs_pushed - __atomic_load_n(&g_jobs_taken, __ATOMIC_ACQUIRE);
        if (depth > g_queue_max)
            g_queue_max = depth;
    }

    g_copyin_ns += TSC_NS(t0, t1);
    if (g_flips <= 60 || (g_flips % 600) == 0) /* the start, then a steady-state sample every ~15 s */
        flog("/data/gta6-timing.txt",
             "frame %llu label %u gens %u: ring-wait %llu us, copyin %llu us, torn %d | queue max %llu, chains done "
             "%llu, shown %llu | last present %llu us | real-only %llu torn %llu ring waits %llu (%llu ms) direct "
             "%llu\n",
             (unsigned long long)g_flips, f.label, gens, (unsigned long long)(waited ? TSC_NS(w0, w1) / 1000 : 0),
             (unsigned long long)(TSC_NS(t0, t1) / 1000), torn ? 1 : 0, (unsigned long long)g_queue_max,
             (unsigned long long)g_chain_done, (unsigned long long)g_present_done,
             (unsigned long long)(g_present_last_ns / 1000), (unsigned long long)g_real_only,
             (unsigned long long)g_torn_skips, (unsigned long long)g_ring_waits,
             (unsigned long long)(g_ring_wait_ns / 1000000ull), (unsigned long long)g_direct_frames);
    if ((g_flips % 120) == 0) /* every ~3-4 s: short live A/B windows (native/tools/fg_measure.py) */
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
            const uint64_t due = g_last_flip_tsc + g_period_ticks;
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
                label_slot *const slot = &g_lslots[n % FLIP_RING];
                slot->handle = b;
                slot->buf = c;
                slot->mode = d;
                slot->arg = e;
                slot->label = (uint32_t)n;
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

/* the frame worker: every published frame, in order (each one's flip is ours to do) - it records and copies; the
 * submit and present threads do the rest (the pipeline above) */
static void *frame_worker(void *arg)
{
    (void)arg;
    uint64_t done = __atomic_load_n(&g_flip_seq, __ATOMIC_ACQUIRE);
    g_worker_done = done;
    __atomic_store_n(&g_chain_gate, done, __ATOMIC_RELEASE);
    __atomic_store_n(&g_chain_done, done, __ATOMIC_RELEASE);
    __atomic_store_n(&g_present_done, done, __ATOMIC_RELEASE);
    g_cmds[0] = g_cmd;
    g_cmds[1] = g_cmd2; /* the old present-copy command buffer, otherwise unused */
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
        drain_pipeline(); /* paused or stopped: everything queued reaches the screen */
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
