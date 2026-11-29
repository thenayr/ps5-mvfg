/* do_frame_zc.inc - spliced into loop_label.inc in place of the copying do_frame (splice script:
 * the Python block in the zero-copy step). The frame step with two paths:
 *
 * ZERO-COPY (patch_lsfg_zerocopy.py + the driver's ps5vk_gta6_memory_at, set up in module_start):
 *   LSFG's frames[p] is our real-frame display buffer of pair p (our_bufs[2p+1]) and its output target
 *   p our generated one (our_bufs[2p]); frame `count` uses pair p = count & 1. Per frame: ONE copy
 *   (the game's frame into real p, non-temporal stores, nothing to flush after), the chain generates
 *   into gen p on the GPU, and both get flipped - no copy-out, no output flush.
 *     - the first frame after arming goes into LSFG's previous-frame slot (real q, q = 1 - p), which
 *       is not on screen then: the next frame interpolates between two real frames.
 *     - paused / draining: the game's own buffer is flipped (the game flips its own again by then).
 * COPYING (the fallback when the zero-copy setup failed): as before, three copies per frame.
 *
 * Both paths use one guard per buffer: g_sub_ring holds which buffer each flip we submitted used,
 * VideoOut's own queued count says how many of the latest are still queued, and the one before them
 * is on screen - a buffer in that window is neither written nor flipped until it leaves it. */

static bool g_zero_copy = false;
static uint32_t g_sub_ring[64];
static uint64_t g_sub_count = 0; /* flips we submitted since arming */
static uint64_t g_copy_ns = 0;

extern "C" void ps5vk_flush_cpu_cache_nofence(const void *address, size_t bytes);
/* the driver's borrowed-memory entry point (patch_driver_memory_at.py) */
extern "C" VkResult ps5vk_gta6_memory_at(VkDevice device, void *address, uint64_t bytes, VkDeviceMemory *out);

static void note_flip(int32_t index)
{
    g_sub_ring[g_sub_count % 64] = (uint32_t)index;
    g_sub_count++;
}

/* on screen or still queued: the last (pending + 1) flips we submitted */
static bool buffer_busy(int32_t handle, int32_t index)
{
    int64_t p = vo_pending(handle);
    if (p < 0)
        p = 2; /* unknown: assume the worst we allow */
    for (int64_t k = 1; k <= p + 1 && k <= (int64_t)g_sub_count && k <= 64; k++)
        if (g_sub_ring[(g_sub_count - (uint64_t)k) % 64] == (uint32_t)index)
            return true;
    return false;
}

static void wait_buffer_free(int32_t handle, int32_t index)
{
    if (!buffer_busy(handle, index))
        return;
    g_guard_waits++;
    for (int i = 0; i < 12; i++) /* ~200 ms */
    {
        (void)sceVideoOutWaitVblank(handle);
        if (!buffer_busy(handle, index))
            return;
    }
    g_guard_timeouts++;
}

/* the game's frame into one of our buffers: drop CPU-cached lines of the source first (the GPU
 * wrote it; a line left from our read two frames ago would be stale), then non-temporal stores -
 * they bypass the cache, so the GPU and the display read the result with nothing flushed after */
__attribute__((target("avx2"))) static void nt_copy(void *dst, const void *src, size_t bytes)
{
    const uint64_t t0 = tsc();
    ps5vk_flush_cpu_cache_nofence(src, bytes);
    _mm_mfence();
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
    g_copy_ns += TSC_NS(t0, tsc());
}

/* a flip we submit, noted for the guard */
static int32_t our_flip(const label_slot &f, int32_t index, int tries)
{
    const int32_t rc = flip_retry((int32_t)f.handle, index, (int32_t)f.mode, (int64_t)f.arg, tries);
    if (rc == 0)
        note_flip(index);
    return rc;
}

/* the real frame failed to flip into our buffers: the game's own buffer, so the frame is not lost */
static void real_flip_failed(const label_slot &f)
{
    if (flip_retry((int32_t)f.handle, (int32_t)f.buf, (int32_t)f.mode, (int64_t)f.arg, 30) == 0)
        note_flip((int32_t)f.buf);
    g_real_fallback_flips++;
    stop_loop("a real flip into our buffers failed");
}

/* mode: 0 = generate, 1 = first frame after arming (real only), 2 = paused / behind (real only) */
static void do_frame(const label_slot &f, int mode)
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
    const int32_t handle = (int32_t)f.handle;
    const void *src = (const void *)(uintptr_t)game_buf(f.buf);
    bool generate = mode == 0 && src != nullptr;
    const uint64_t t0 = tsc();

    int32_t gen_index = -1, real_index = -1; /* VideoOut buffer indices */
    void *real_dst = nullptr;
    void *frame = nullptr; /* the copying path's LSFG frame image */
    if (g_zero_copy)
    {
        const uint64_t p = g_backend->FrameCount() & 1;
        if (mode == 2)
        {
            /* paused or behind: the game's own buffer, no copy, no chain */
            real_index = (int32_t)f.buf;
        }
        else if (mode == 1)
        {
            /* the first frame after arming: LSFG's previous-frame slot (real q), not on screen now */
            const uint64_t q = p ^ 1;
            real_index = (int32_t)(g_our_start + q * 2 + 1);
            real_dst = (void *)(uintptr_t)g_our_bufs[q * 2 + 1];
        }
        else
        {
            gen_index = (int32_t)(g_our_start + p * 2);
            real_index = (int32_t)(g_our_start + p * 2 + 1);
            real_dst = (void *)(uintptr_t)g_our_bufs[p * 2 + 1];
            wait_buffer_free(handle, gen_index); /* the chain writes it */
        }
        if (real_dst)
        {
            wait_buffer_free(handle, real_index);
            if (src)
                nt_copy(real_dst, src, (size_t)g_buf_bytes);
        }
    }
    else
    {
        /* the copying path: alternate pairs, three copies */
        const uint64_t p = (g_pair++) & 1;
        gen_index = (int32_t)(g_our_start + p * 2);
        real_index = (int32_t)(g_our_start + p * 2 + 1);
        wait_buffer_free(handle, gen_index);
        wait_buffer_free(handle, real_index);
        frame = g_backend->FrameMapped(); /* Input(count), captured before Record */
        g_frame_mapped = frame != nullptr;
        if (!frame)
            generate = false;
        if (generate)
        {
            memcpy(frame, src, (size_t)g_buf_bytes);
            ps5vk_flush_cpu_cache(frame, (size_t)g_buf_bytes);
        }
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

    /* 3. present: generated then real */
    if (g_zero_copy)
    {
        if (made && gen_index >= 0)
        {
            g_last_rc = our_flip(f, gen_index, 2);
            g_submitted++;
            if (g_last_rc == 0)
                g_submit_ok++;
        }
        g_last_real_rc = our_flip(f, real_index, 30);
        g_real_flips++;
        if (g_last_real_rc != 0)
            real_flip_failed(f);
    }
    else
    {
        if (made)
        {
            void *out = g_present_mapped ? g_present_mapped : g_backend->OutputMapped();
            if (out)
            {
                ps5vk_flush_cpu_cache(out, (size_t)g_buf_bytes);
                memcpy((void *)(uintptr_t)g_our_bufs[gen_index - (int32_t)g_our_start], out, (size_t)g_buf_bytes);
                g_last_rc = our_flip(f, gen_index, 2);
                g_submitted++;
                if (g_last_rc == 0)
                    g_submit_ok++;
            }
        }
        const void *real = generate && frame ? frame : src;
        if (real)
        {
            memcpy((void *)(uintptr_t)g_our_bufs[real_index - (int32_t)g_our_start], real, (size_t)g_buf_bytes);
            g_last_real_rc = our_flip(f, real_index, 30);
            g_real_flips++;
            if (g_last_real_rc != 0)
                real_flip_failed(f);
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
             "frame %llu label %u mode %d made %d zc %d: guard+copyin %llu us, chain %llu us, present %llu us, "
             "real_rc %d, guard_waits %llu\n",
             (unsigned long long)g_flips, f.label, mode, made ? 1 : 0, g_zero_copy ? 1 : 0,
             (unsigned long long)(TSC_NS(t0, t1) / 1000), (unsigned long long)(TSC_NS(t1, t2) / 1000),
             (unsigned long long)(TSC_NS(t2, t3) / 1000), (int)g_last_real_rc, (unsigned long long)g_guard_waits);
    if ((g_flips % 300) == 0) /* every ~10 s: keep the title's writes few over a long session */
        write_counters("running");
    if (!g_stopped && g_burst_left > 0 && --g_burst_left == 0)
        stop_loop("burst complete");
}
