/* loop_label.inc - spliced into lsfg_test.cpp by splice_loop_label.py (replaces do_frame,
 * flip_hook and frame_worker). M3d "label + present thread" (HANDOFF item 11):
 *  - the SetFlip hook keeps the 30 fps deadline, then INSTEAD of the game's flip packet writes a
 *    colour flush + a bottom-of-pipe label "frame N rendered" into the game's own DCB and returns
 *    that packet (sceAgcDcbSetFlip returns the packet pointer; NULL = failure). If AGC refuses, or
 *    the worker is too far behind, it forwards the game's real flip and stops the loop.
 *  - the worker takes EVERY published frame in order (a frame whose flip we replaced must be
 *    flipped by us, or the game loses a flip): waits for its label (the frame is fully rendered:
 *    no early copy, no ping), copies it into LSFG's frame image, runs the chain, then flips the
 *    generated frame and right after it the real one (from LSFG's copy of it) with the game's
 *    flipArg - so gen(N-1/2) is on screen before N. Behind by a frame or more: real flip only.
 *  - after stop the hook forwards the game's flips again; the worker drains what is left. */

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
static uint64_t g_label_fallbacks = 0, g_pair = 0;
static int32_t g_last_real_rc = 0;
static uint64_t g_arms = 1, g_pauses = 0, g_real_fallback_flips = 0;

/* ---- display pacing (run 233835: after 257 s the flip queue was full - 0x80290012 - the game lost a
 * flip and crashed; on the way there our 4 buffers were rewritten while still queued, the squares).
 * The CPU-clock limiter ran a hair fast (1596 vs 1596.3 MHz) against a 59.94 Hz display. Now:
 *  - the limiter uses the real TSC frequency (sceKernelGetTscFrequency),
 *  - the hook waits while VideoOut already holds more than 2 of our flips (back-pressure: the game
 *    runs exactly as fast as the display shows frames, whatever its refresh rate),
 *  - the worker writes a pair only once at most 1 flip is still queued (the pair from two frames
 *    ago can then be neither queued nor on screen),
 *  - a refused flip waits a vblank and retries instead of being dropped.
 * Flip status as PS5SX2 reads it on this console (orbis_ps5vk_cpuflip.c, OrbisLatProbe.cpp): a
 * uint64_t[16], [0] flips shown, [3] the last shown flipArg, [6] >> 32 the flips still queued. */
extern "C" int32_t sceVideoOutGetFlipStatus(int32_t handle, uint64_t status[16]);
extern "C" int32_t sceVideoOutWaitVblank(int32_t handle);
extern "C" uint64_t sceKernelGetTscFrequency(void);
#define VO_FLIP_QUEUE_FULL ((int32_t)0x80290012)
static uint64_t g_tsc_hz = 1596300119ull;                      /* replaced by the kernel's figure */
static uint64_t g_period_ticks = 53210004ull;                  /* 33.333 ms at g_tsc_hz */
static uint64_t g_bp_waits = 0, g_bp_wait_ns = 0;              /* hook back-pressure */
static uint64_t g_guard_waits = 0, g_guard_timeouts = 0;       /* worker pair guard */
static uint64_t g_flip_retries = 0;
static int64_t g_pending_max = 0;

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

/* ---- the owner's toggle (run until the game exits): the directory /data/gta6-fg-off means off.
 * FTP can make and remove directories on this console (STOR is refused), so from the PC:
 * native/tools/fg_toggle.py off | on | status. */
#include <sys/stat.h>
#define FG_OFF_FLAG "/data/gta6-fg-off"
static bool fg_wanted(void)
{
    struct stat st;
    return stat(FG_OFF_FLAG, &st) != 0;
}

/* a pause, not an error: the hook forwards the game's own flips again at once, the worker drains
 * what was already published, the handle goes back to the game's 30 Hz; the toggle can re-arm */
static void fg_pause(const char *why)
{
    if (g_stopped)
        return;
    g_stopped = true;
    g_pauses++;
    g_loop_end_tsc = tsc();
    if (g_handle >= 0)
        g_rate_restore_rc = sceVideoOutSetFlipRate((int32_t)g_handle, 1);
    write_counters(why);
}

/* the driver's own answer: does every compute dispatch end with the cache barrier right now
 * (gpu_wait on, no stuck wait turned it off, vk_nocsbarrier not set) - ps5vk_queue.c */
extern "C" uint32_t ps5vk_debug_compute_barrier(VkDevice device);

static void label_counters_append(void)
{
    flog("/data/gta6-lsfg-run.txt",
         "pacing: tsc_hz %llu period_ticks %llu pending_now %lld pending_max %lld bp_waits %llu bp_wait_ms %llu "
         "guard_waits %llu guard_timeouts %llu flip_retries %llu\n"
         "label loop: state %s arms %llu pauses %llu real_fallback_flips %llu | compute_barrier %u published %llu "
         "worker_done %llu real_flips %llu (last rc %d) real_only %llu "
         "label_wait_ms %llu label_timeouts %llu fallbacks %llu label_now %u\n",
         (unsigned long long)g_tsc_hz, (unsigned long long)g_period_ticks,
         (long long)(g_handle >= 0 ? vo_pending((int32_t)g_handle) : -9), (long long)g_pending_max,
         (unsigned long long)g_bp_waits, (unsigned long long)(g_bp_wait_ns / 1000000ull),
         (unsigned long long)g_guard_waits, (unsigned long long)g_guard_timeouts, (unsigned long long)g_flip_retries,
         g_fatal ? "STOPPED (error)" : g_stopped ? "off" : "ON", (unsigned long long)g_arms,
         (unsigned long long)g_pauses, (unsigned long long)g_real_fallback_flips,
         g_vkdevice ? ps5vk_debug_compute_barrier(g_vkdevice) : 9u,
         (unsigned long long)g_flip_seq, (unsigned long long)g_worker_done, (unsigned long long)g_real_flips,
         (int)g_last_real_rc, (unsigned long long)g_real_only, (unsigned long long)(g_label_wait_ns / 1000000ull),
         (unsigned long long)g_label_timeouts, (unsigned long long)g_label_fallbacks,
         g_label ? (unsigned)*g_label : 0u);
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

static void do_frame(const label_slot &f, bool generate)
{
    g_flips++;
    if (!g_stopped)
    {
        /* 60 Hz on the handle while we run (the hook holds the game at 30) */
        g_handle = (int64_t)(int32_t)f.handle;
        g_rate_rc = sceVideoOutSetFlipRate((int32_t)f.handle, 0);
        g_rate_calls++;
    }
    /* 1. the frame is fully rendered once its label is in */
    if (f.label)
        (void)wait_label(f.label);
    const uint64_t t0 = tsc();
    const void *src = (const void *)(uintptr_t)game_buf(f.buf);
    void *frame = g_backend->FrameMapped(); /* Input(count): this frame's image, captured before Record */
    g_frame_mapped = frame != nullptr;
    if (!frame || !src)
        generate = false;
    if (generate)
    {
        memcpy(frame, src, (size_t)g_buf_bytes);
        ps5vk_flush_cpu_cache(frame, (size_t)g_buf_bytes);
    }
    const uint64_t t1 = tsc();

    /* 2. the chain */
    bool made = false;
    if (generate)
    {
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        if (vkResetCommandBuffer(g_cmd, 0) == VK_SUCCESS && vkBeginCommandBuffer(g_cmd, &bi) == VK_SUCCESS)
        {
            made = g_backend->Record(g_cmd);
            const VkResult end_rc = vkEndCommandBuffer(g_cmd);
            if (end_rc != VK_SUCCESS)
            {
                g_last_submit_rc = (int64_t)end_rc;
                stop_loop("vkEndCommandBuffer failed");
                made = false;
            }
            else if (!submit_wait(g_cmd, "chain"))
                made = false;
        }
        else
            stop_loop("command buffer reset/begin failed");
    }
    else
        g_real_only++;
    const uint64_t t2 = tsc();
    if (made)
        g_generated++;

    /* 3. present: generated then real, from one of two pairs of our display buffers (the pair a frame
     * uses was last on screen two frames ago). Both carry the game's flipArg (runs 223919+ flipped
     * generated frames with it without trouble); the real one is what the game's flip events count. */
    const uint64_t pair = (g_pair++) & 1;
    const uint64_t gen_index = pair * 2, real_index = pair * 2 + 1;
    /* the guard: this pair was last flipped two frames ago. With at most 1 flip still queued (the
     * last frame's real), both of its buffers are off screen and out of the queue - wait for that,
     * a vblank at a time, up to ~200 ms (run 233835's squares were buffers rewritten while queued) */
    {
        int64_t p = vo_pending((int32_t)f.handle);
        if (p > 1)
        {
            g_guard_waits++;
            for (int i = 0; p > 1 && i < 12; i++)
            {
                (void)sceVideoOutWaitVblank((int32_t)f.handle);
                p = vo_pending((int32_t)f.handle);
            }
            if (p > 1)
                g_guard_timeouts++;
        }
    }
    if (made)
    {
        void *out = g_present_mapped ? g_present_mapped : g_backend->OutputMapped();
        if (out)
        {
            ps5vk_flush_cpu_cache(out, (size_t)g_buf_bytes);
            memcpy((void *)(uintptr_t)g_our_bufs[gen_index], out, (size_t)g_buf_bytes);
            /* a generated frame is worth 2 vblanks of retrying, no more */
            g_last_rc = flip_retry((int32_t)f.handle, (int32_t)(g_our_start + gen_index), (int32_t)f.mode,
                                   (int64_t)f.arg, 2);
            g_submitted++;
            if (g_last_rc == 0)
                g_submit_ok++;
        }
    }
    /* the real frame: LSFG's copy of it when it ran (the game's buffer may already be in use again),
     * else the game's buffer itself */
    const void *real = generate && frame ? frame : src;
    if (real)
    {
        memcpy((void *)(uintptr_t)g_our_bufs[real_index], real, (size_t)g_buf_bytes);
        /* the real frame must reach the screen: retry up to 30 vblanks (~0.5 s) */
        g_last_real_rc = flip_retry((int32_t)f.handle, (int32_t)(g_our_start + real_index), (int32_t)f.mode,
                                    (int64_t)f.arg, 30);
        g_real_flips++;
        if (g_last_real_rc != 0)
        {
            /* our buffers refused (e.g. the game re-registered its display buffers after rest
             * mode): flip the game's own buffer for this frame so it is not lost, and stop */
            (void)flip_retry((int32_t)f.handle, (int32_t)f.buf, (int32_t)f.mode, (int64_t)f.arg, 30);
            g_real_fallback_flips++;
            stop_loop("a real flip into our buffers failed");
        }
    }
    const uint64_t t3 = tsc();

    g_copyin_ns += TSC_NS(t0, t1);
    g_gpu_ns += TSC_NS(t1, t2);
    g_copyout_ns += TSC_NS(t2, t3);
    const uint64_t total = TSC_NS(t0, t3);
    if (total < g_total_min)
        g_total_min = total;
    if (total > g_total_max)
        g_total_max = total;
    g_total_acc += total;
    if (g_flips <= 60)
        flog("/data/gta6-timing.txt",
             "frame %llu label %u gen %d made %d: label-wait-total %llu us, copyin %llu us, chain %llu us, "
             "present (gen+real copies + flips) %llu us, real_rc %d, backlog-real-only so far %llu\n",
             (unsigned long long)g_flips, f.label, generate ? 1 : 0, made ? 1 : 0,
             (unsigned long long)(g_label_wait_ns / 1000), (unsigned long long)(TSC_NS(t0, t1) / 1000),
             (unsigned long long)(TSC_NS(t1, t2) / 1000), (unsigned long long)(TSC_NS(t2, t3) / 1000),
             (int)g_last_real_rc, (unsigned long long)g_real_only);
    if ((g_flips % 300) == 0) /* every ~10 s: keep the title's writes few over a long session */
        write_counters("running");
    if (!g_stopped && g_burst_left > 0 && --g_burst_left == 0)
        stop_loop("burst complete");
}

typedef uint64_t (*fn6)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
static uint64_t flip_hook(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    if (g_loop_ready && !g_stopped)
    {
        /* our 30 fps lock (the handle's flip rate is 60 Hz while the loop runs) */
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

        /* back-pressure from the display: while VideoOut still holds more than 2 of our flips (one
         * frame's generated + real), wait - at most 100 ms (run 233835 overflowed its queue) */
        {
            const uint64_t w0 = tsc();
            int64_t p = vo_pending((int32_t)b);
            int spins = 0;
            while (p > 2 && spins < 200)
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
        /* run 231427: the loop can stop during the waits above; a frame published after the
         * worker has exited would lose its flip - so check again, and let the game flip it itself */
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
        /* fall back: the game's own flip for this frame. Too far behind is a pause (the toggle
         * re-arms); AGC refusing the label is an error stop. */
        g_label_fallbacks++;
        if (n - g_worker_done >= FLIP_RING - 2)
            fg_pause("worker too far behind");
        else
            stop_loop("AGC refused the label");
    }
    return ((fn6)g_orig_setflip)(a, b, c, d, e, f);
}

/* the frame worker: every published frame, in order (each one's flip is ours to do) */
static void *frame_worker(void *arg)
{
    (void)arg;
    uint64_t done = __atomic_load_n(&g_flip_seq, __ATOMIC_ACQUIRE);
    g_worker_done = done;
    /* run 230716: the first chain in label mode hung - the game's last GPU-flipped buffer was still
     * on screen, the game's next frame renders into it and its GPU work waits for it to leave the
     * screen, and our chain queued behind that wait. So the first frame is flipped real-only: the
     * screen moves to our buffers, and from then on the game's own buffers are never displayed. */
    bool first = true;
    bool want = true;
    uint64_t next_poll = 0;
    uint64_t idle_since = 0; /* when the worker last saw nothing pending while paused */
    for (;;)
    {
        /* the owner's toggle, twice a second: the directory /data/gta6-fg-off means off */
        const uint64_t now = tsc();
        if (now >= next_poll)
        {
            want = fg_wanted();
            next_poll = now + NS_TO_TSC(500000000ull);
        }
        const uint64_t s = __atomic_load_n(&g_flip_seq, __ATOMIC_ACQUIRE);
        if (s != done)
        {
            /* a published frame (its flip is ours to do), in order */
            idle_since = 0;
            const uint64_t next = done + 1;
            const label_slot slot = g_lslots[next % FLIP_RING];
            /* the first frame after arming, behind by a frame or more, or paused: real flip only */
            do_frame(slot, !first && !g_stopped && s == next);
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
        /* paused (or stopped for good). A hook already past its g_stopped check may still publish
         * one frame, so arm again only after 100 ms with nothing pending. */
        if (want && !g_fatal)
        {
            if (idle_since == 0)
                idle_since = tsc();
            else if (TSC_NS(idle_since, tsc()) > 100000000ull)
            {
                first = true; /* the game's own buffer is on screen again: the first frame goes real-only */
                g_last_flip_tsc = 0;
                g_loop_end_tsc = 0;
                g_arms++;
                g_stopped = false; /* the hook takes the next frame */
                idle_since = 0;
                write_counters("armed (toggle on)");
            }
            usleep(1000);
            continue;
        }
        idle_since = 0;
        usleep(20000); /* off: look again at the toggle, cheaply */
    }
    return nullptr;
}
