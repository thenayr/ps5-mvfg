/* vr.inc - GTA VI in the PSVR2, in 3D from the game's depth (VR-DESIGN.md §6). Included by loop_label_inline.inc
 * with G6_VR=1; idle until /data/gta6-fg-vr exists.
 *
 * The headset path is HLA-PSVR2's (GPL-3.0, ps5xr/runtime/src/psvr2.c) as ported in gta6-dump/vr/vrpresent.c:
 *   load libSceHmd2 (sysmodule 0x12a) + libSceVrTracker2 (0x12b), bind their 13.60 exports by module base + offset
 *   after a rodata anchor check; sceHmd2Initialize -> Open(foreground user) -> tracker QueryMemory/Initialize/
 *   RegisterDevice -> reprojection QuerySizeAlign/Initialize (~129 MiB of direct memory) -> EnableVrMode(120 Hz) ->
 *   VideoOut bus 32 with one type-0x10 layer per buffer -> wait for VR-port vblanks -> per frame BeginFrame ->
 *   SetParam (FOV tangents, render pose, predicted display time) -> SubmitFlip.
 *
 * VR output (console 2026-12-01: smooth, right colours, depth): Hmd2's reprojection keeps a window fixed in the
 * room (render pose identity, tangents a 16:9 window; half-width tangent from the flag file's content, re-read
 * live). Only eye pairs are flipped: VR buffers 4..9, side by side and linear, which vrstereo.comp writes in the
 * generator's block from each 4K frame and its depth (vr_record) - the game's display words are packed 10-bit and
 * are unpacked there. VR buffers 0..3 are our 4 registered TV buffers (g_our_bufs), shown only while no generator
 * runs: flipped with one, ten frames went in and Hmd2's queue wedged for the rest of the process.
 * In VR mode the generated frames are not flipped into bus 0 (the TV keeps the game's own flips): each block's
 * frames fall on the headset's refresh grid (vr_plan_block), the present thread queues their pairs (vr_enqueue)
 * and the VR thread shows the oldest at every refresh.
 * EnableVrMode needs the AV service patched (vr_av_gate: the loader does it on request).
 *
 * Live switches: /data/gta6-fg-vr (file: on; its content = the window's half-width tangent, or `auto`: the game's
 * own field of view, so everything shows at its true size), /data/gta6-fg-vr-ipd (the eye baseline in mm, default
 * 63; 0 = flat), /data/gta6-fg-vr-sharp (sharpening, 0 .. 1, default 0.6). Read when the output starts (toggle the
 * VR flag to apply): /data/gta6-fg-vr-hz (120, else 90 Hz), /data/gta6-fg-vr-fps (the game's frame rate while the
 * headset shows it, default the refresh / 3), /data/gta6-fg-vr-swaprb (red/blue swapped in the eye descriptors).
 * Log: /data/gta6-vr.txt. */

#include <math.h>
#include <stdlib.h>

/* lsfg_test.cpp declares these after the loop is included */
extern "C" int64_t sceKernelGetDirectMemorySize(void);
extern "C" int32_t sceKernelAllocateDirectMemory(int64_t, int64_t, size_t, size_t, int, int64_t *);
extern "C" int32_t sceKernelAvailableDirectMemorySize(int64_t, int64_t, uint64_t, uint64_t *, uint64_t *);
extern "C" int32_t sceKernelMapDirectMemory(void **, size_t, int, int, int64_t, size_t);
#define VR_FLAG "/data/gta6-fg-vr"
#define VR_SWAPRB_FLAG "/data/gta6-fg-vr-swaprb"
#define VR_IPD_FLAG "/data/gta6-fg-vr-ipd" /* the eye baseline in mm, live; 0 = flat */
#define VR_IPD_DEFAULT 63.0f
#define VR_SHARP_FLAG "/data/gta6-fg-vr-sharp" /* contrast-adaptive sharpening of the eye pairs, 0 .. 1, live */
#define VR_SHARP_DEFAULT 0.6f
#define VR_DISPARITY_CAP 96.0f /* eye px (~4.6 degrees at 95 wide): nearer than ~0.6 m reads as 0.6 m */
#define VR_SETTLE_US UINT64_C(2000000) /* least time from EnableVrMode to the first flip: the link retrains ~1 s */
#define VR_LOG "/data/gta6-vr.txt"
#define VR_TAN_DEFAULT 1.1f /* 95 degrees wide; not yet compared in real VR mode */
#define VR_MODE_90HZ UINT64_C(0x2000c)
#define VR_MODE_120HZ UINT64_C(0x2000f)
#define VR_HZ_FLAG "/data/gta6-fg-vr-hz" /* the headset's refresh: 120, else 90; read when the output starts */
#define VR_FPS_FLAG "/data/gta6-fg-vr-fps" /* the game's frame rate in VR mode (default refresh / 3); read then too */
#define VR_QUEUE_FULL ((int32_t)0x8a72001a)
#define VR_NO_DEVICE ((int32_t)0x8a720007) /* sceHmd2Open: the device fds are -1 (Hmd2 loaded before the headset) */
#define VO_BUSY ((int32_t)0x80290009)
#define VR_FRAME_W 3840u
#define VR_FRAME_H 2160u
#define VR_EYE_BASE 4 /* VR buffers 0..3: our TV buffers; 4..10: the eye pairs */
#define VR_EYES 7 /* eye-pair slots, one per frame in turn: 7 keep a queued frame's slot (vr_enqueue_block) */
#define VR_NBUF (VR_EYE_BASE + VR_EYES)
#define VR_EYE_GUARD 384u /* a black band before, between and after the eye images (vrstereo.comp) */
#define VR_EYE_TEX_W (VR_FRAME_W + 3u * VR_EYE_GUARD)
#define VR_EYE_BYTES ((size_t)VR_EYE_TEX_W * VR_FRAME_H * 4u)

extern "C" int32_t sceSysmoduleLoadModule(uint16_t id);
extern "C" int32_t sceUserServiceGetForegroundUser(int32_t *user);
extern "C" uint64_t sceKernelGetProcessTime(void);
extern "C" int32_t sceVideoOutOpen(int32_t user, int32_t bus, int32_t index, const void *param);
extern "C" int32_t sceVideoOutClose(int32_t handle);
extern "C" void sceVideoOutSetBufferAttribute2(void *attr, uint64_t pixel_format, uint32_t tiling, uint32_t width,
                                               uint32_t height, uint64_t option, uint32_t dcc_control, uint64_t dcc_cb);
extern "C" int32_t sceVideoOutRegisterBuffers2(int32_t handle, int32_t set, int32_t start, void *buffers, int32_t count,
                                               void *attr, int32_t category, void *option);
extern "C" int32_t sceVideoOutUnregisterBuffers(int32_t handle, int32_t set);
extern "C" int32_t sceVideoOutConfigureOutput(int32_t handle, uint64_t mode, const void *a, const void *b, uint64_t c);
extern "C" int32_t sceVideoOutGetVblankStatus(int32_t handle, void *status);

/* the module behind a sysmodule id, and its segments (HLA's module_info_t). sceKernelGetModuleList lists only the
 * title's own modules here (eboot.bin, libc.prx, one NP prx), and sceKernelVirtualQuery skips the system libraries,
 * so the handle comes from libSceSysmodule (verified with ps5debug on 13.60: 0x12a -> libSceHmd2.sprx). */
extern "C" int32_t sceSysmoduleGetModuleHandleInternal(uint32_t id, int32_t *handle);
struct vr_module_info
{
    uint64_t size;
    char name[256];
    struct
    {
        uint64_t addr;
        uint32_t size;
        int32_t prot;
    } seg[4];
    uint32_t nseg;
    uint8_t fingerprint[20];
};
extern "C" int32_t sceKernelGetModuleInfo(int32_t handle, vr_module_info *info);

/* 13.60 export offsets (HLA's vr_exports_1360.h) and the anchors that prove the build */
#define HMD2_INITIALIZE 0x2a670u
#define HMD2_OPEN 0x2a740u
#define HMD2_GET_FOV 0x27940u
#define HMD2_REP_QUERY_BUFFER 0x218c0u
#define HMD2_REP_QUERY_DISPLAY 0x21940u
#define HMD2_REP_INITIALIZE 0x21a00u
#define HMD2_REP_ENABLE 0x21f00u
#define HMD2_REP_DISABLE 0x21f90u
#define HMD2_REP_BEGIN 0x220d0u
#define HMD2_REP_PREDICT 0x220e0u
#define HMD2_REP_SET_PARAM 0x22110u
#define HMD2_ANCHOR 0x7c686u
#define HMD2_ANCHOR_TEXT "Not Initialized"
/* not an export: Hmd2's own module start, which opens /dev/hmd2_cmd + /dev/hmd2_imu once (step 0, VR-DESIGN.md §2),
 * and the cmd fd it keeps */
#define HMD2_DEVICE_START 0x2b140u
#define HMD2_CMD_FD 0xb803cu
#define TRK_QUERY_MEMORY 0xe0u
#define TRK_INITIALIZE 0x230u
#define TRK_REGISTER_DEVICE 0x11e0u
#define TRK_GET_RESULT 0x2890u
#define TRK_ANCHOR 0x1225e5u
#define TRK_ANCHOR_TEXT "MININLIERS-FOR-MULTICAMSTRICTGRAVITYBOOT"

struct vr_size_align
{
    uint64_t size, align;
};
static struct
{
    int (*init)(const void *);
    int (*open)(int32_t, int32_t, int32_t, const void *);
    int (*get_fov)(float *);
    vr_size_align (*rep_qbuf)(void);
    vr_size_align (*rep_qdisp)(void);
    int (*rep_init)(const void *, const void *);
    int (*rep_enable)(uint64_t);
    int (*rep_disable)(void);
    int (*rep_begin)(uint64_t);
    int (*rep_predict)(uint64_t, uint64_t *);
    int (*rep_set_param)(uint32_t, uint64_t, const void *, const void *);
    int (*device_start)(uint64_t, uint64_t);
    int (*trk_query)(const void *, void *);
    int (*trk_init)(const void *);
    int (*trk_register)(int32_t, int32_t);
    int (*trk_result)(const void *, void *);
    int32_t hmd; /* the open handle, registered with the tracker */
    uintptr_t hmd2_base, trk_base;
} g_vr;

enum
{
    VR_IDLE = 0,  /* nothing done yet, or the headset was not there: retried while the flag exists */
    VR_READY = 1, /* Hmd2 open, tracker + reprojection initialised */
    VR_FAILED = 2 /* a step after the allocations failed: off for this session */
};
static int g_vr_state = VR_IDLE;
static volatile bool g_vr_output = false; /* VR mode + bus 32 running (read by the worker: stereo or not) */
static volatile bool g_vr_mode_on = false; /* EnableVrMode took: only then may generated frames skip the TV */
static volatile uint32_t g_vr_hz = 90u;    /* the headset's refresh (VR_HZ_FLAG) */
/* the game's frame period while the headset shows it (the flip hook's limiter), 0 = the TV's. Uncapped, GTA filled the
 * GPU and the headset's compositor (Hmd2's reprojection, on the GPU too) missed refreshes: the VR port counted 67 .. 81
 * vblanks a second at 33 .. 38 fps against 90 at the 40 fps cap (console 2026-12-01), every miss a hitch head
 * movement showed. Refresh / 3 leaves it headroom and gives each game frame exactly 3 refreshes (vr_plan_block). */
static volatile uint64_t g_vr_game_period = 0;
static int32_t g_vr_vh = -1;
/* the VR buffer to show: 0..3 our TV buffers (one frame in both eyes), VR_EYE_BASE.. the eye pairs (step 2) */
static volatile int32_t g_vr_latest = -1;
static volatile float g_vr_tan = VR_TAN_DEFAULT;
static volatile bool g_vr_tan_auto = false; /* the flag says `auto`: g_vr_tan follows the game's field of view */
static float g_vr_fov[4] = {1.842f, 0.947f, 1.329f, 1.329f}; /* the headset's tangents: temple, nose, up, down */
static volatile float g_vr_ipd_mm = VR_IPD_DEFAULT; /* the eye baseline; 0 = flat (both eyes the TV's frame) */
static volatile float g_vr_sharp = VR_SHARP_DEFAULT;
static uint64_t g_vr_frames = 0, g_vr_ok = 0, g_vr_begin_fails = 0, g_vr_queue_full = 0, g_vr_submit_fails = 0;
static uint64_t g_vr_no_frame = 0, g_vr_device_restarts = 0, g_vr_starts = 0, g_vr_stereo_frames = 0;
static int32_t g_vr_last_begin_rc = 0, g_vr_last_submit_rc = 0, g_vr_last_param_rc = 0;
/* the registration: one layer set per buffer; kept for as long as it is registered */
static uint8_t g_vr_layer[VR_NBUF][0x130];
static struct
{
    void *layers;
    uint32_t count, pad;
} g_vr_sets[VR_NBUF];
static struct
{
    void *data, *metadata, *reserved0, *reserved1;
} g_vr_bufs[VR_NBUF];
static uint8_t g_vr_attr[80];

/* ---- step 2: the eye pairs (vrstereo.comp), written in the generator's block ----
 * VR_EYES side-by-side textures (guard band, left eye, band, right eye, band) in one host-visible buffer (its mapping
 * is its GPU address): per output set (the block's target), gen 1, gen 2 and the real frame. */
#include "vrstereo_spv.h"
struct vr_stereo_push
{
    uint32_t seq, slot, rw, rh;
    float sx, sy, near_z, k, cap;
    uint32_t flags, phase; /* phase: 0 = mark where each depth texel lands, 1 = the eye pair, 2 = clear the marks */
    float tw;      // the window's half-width tangent
    float fov[6];  // the headset's tangents: left temple, left nose, right temple, right nose, up, down
    float rot[9];  // the head's frame to the window's, rows
    float sharp;   // contrast-adaptive sharpening, 0 = off .. 1
};
static VkPipeline g_vr_st_pipe = VK_NULL_HANDLE;
static VkPipelineLayout g_vr_st_layout = VK_NULL_HANDLE;
static VkDescriptorSetLayout g_vr_st_dsl = VK_NULL_HANDLE;
static VkDescriptorSet g_vr_st_gen[2][2] = {}; /* [generation][output set] */
static VkDescriptorSet g_vr_st_real[3] = {};   /* [frame count % 3] */
static uint8_t *g_vr_eye = nullptr;            /* the buffer's mapping = its GPU address */
static VkBuffer g_vr_land = VK_NULL_HANDLE;    /* phase 0's marks, one uint per window cell of each eye */
#define VR_LAND_BYTES ((size_t)VR_FRAME_W * VR_FRAME_H * 4u)
static uint64_t g_vr_stereo_blocks = 0;

/* The window's facing (radians: yaw about +Y, then pitch about +X). Fixed in the room while the head looks within the
 * zone of it, else it slides along at the zone's edge. The zone ends 20 degrees short of the window's edges, so they
 * can be looked at (at least 25 degrees across, 15 up and down). */
static float g_vr_win_yaw = 0.0f, g_vr_win_pitch = 0.0f;
static uint64_t g_vr_pose_fails = 0;
static uint32_t g_vr_pose_rc = 0; /* the last sceVrTracker2GetResult */
struct vr_pose
{
    float pos[3];  /* metres, the tracker's space */
    float quat[4]; /* xyzw */
};
static vr_pose g_vr_block_pose[8]; /* the head pose each block's pairs were drawn from (vr_record_begin), by seq */
#define VR_RENDER_AHEAD_US 25000u  /* from a block's recording to its pairs' display, about */
#define VR_BEGIN_PHASE_US 1000u    /* the VR thread begins each frame this long after a vblank of the headset */

static void vr_face_track(float head, float zone, float *win)
{
    float d = head - *win;
    d -= 6.2831853f * floorf((d + 3.14159265f) / 6.2831853f); /* the short way round */
    if (d > zone)
        *win += d - zone;
    else if (d < -zone)
        *win += d + zone;
}

/* the head's pose at process time time_us: the tracker's result for the open handle (HLA's tracker_get: 0x20 bytes
 * in, pose at +0x60 / +0x70); false when it has none */
static bool vr_head_pose(uint64_t time_us, vr_pose *out)
{
    struct /* 0x20 or 0x30 bytes, or GetResult answers 0x8a740006 (console 2026-12-01: 0x18 did) */
    {
        uint32_t size;
        int32_t handle;
        uint32_t flags; /* must be 0 */
        uint32_t pad;
        uint64_t time;
        uint64_t reserved;
    } tp = {};
    static_assert(sizeof(tp) == 0x20, "sceVrTracker2GetResult's param is 0x20 bytes");
    tp.size = sizeof(tp);
    tp.handle = g_vr.hmd;
    tp.time = time_us;
    uint8_t tr[0x400] __attribute__((aligned(16)));
    memset(tr, 0, sizeof(tr));
    const int trc = g_vr.trk_result(&tp, tr);
    g_vr_pose_rc = (uint32_t)trc;
    static uint32_t s_logged = 0, s_last_rc = 1;
    if (s_logged < 6 && (s_logged == 0 || (uint32_t)trc != s_last_rc))
    { /* the first answer, then each change of rc */
        s_logged++;
        s_last_rc = (uint32_t)trc;
        const float *f = (const float *)tr;
        flog(VR_LOG, "pose: GetResult(handle 0x%08x, time %llu) -> 0x%08x | pos %.3f %.3f %.3f quat %.3f %.3f %.3f %.3f\n",
             (unsigned)g_vr.hmd, (unsigned long long)time_us, (unsigned)trc, (double)f[0x60 / 4], (double)f[0x64 / 4],
             (double)f[0x68 / 4], (double)f[0x70 / 4], (double)f[0x74 / 4], (double)f[0x78 / 4], (double)f[0x7c / 4]);
    }
    if (trc != 0)
    {
        g_vr_pose_fails++;
        return false;
    }
    memcpy(out->pos, tr + 0x60, sizeof(out->pos));
    memcpy(out->quat, tr + 0x70, sizeof(out->quat));
    return true;
}

/* the window turns after the head's facing (-Z turned by q) once it leaves the zone */
static void vr_window_follow(const float q[4], float tw)
{
    const float fx = -2.0f * (q[0] * q[2] + q[3] * q[1]);
    const float fy = 2.0f * (q[3] * q[0] - q[1] * q[2]);
    const float fz = 2.0f * (q[0] * q[0] + q[1] * q[1]) - 1.0f;
    const float margin = 0.349f; /* 20 degrees */
    vr_face_track(atan2f(-fx, -fz), fmaxf(0.4363f, atanf(tw) - margin), &g_vr_win_yaw);
    vr_face_track(asinf(fmaxf(-1.0f, fminf(1.0f, fy))), fmaxf(0.2618f, atanf(tw * (9.0f / 16.0f)) - margin),
                  &g_vr_win_pitch);
}

static void vr_window_quat(float q[4]) /* yaw about +Y, then pitch about +X */
{
    const float cy = cosf(g_vr_win_yaw * 0.5f), sy = sinf(g_vr_win_yaw * 0.5f);
    const float cp = cosf(g_vr_win_pitch * 0.5f), sp = sinf(g_vr_win_pitch * 0.5f);
    q[0] = cy * sp;
    q[1] = sy * cp;
    q[2] = -sy * sp;
    q[3] = cy * cp;
}

static void vr_quat_matrix(const float q[4], float m[9]) /* rows */
{
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    m[0] = 1.0f - 2.0f * (y * y + z * z), m[1] = 2.0f * (x * y - w * z), m[2] = 2.0f * (x * z + w * y);
    m[3] = 2.0f * (x * y + w * z), m[4] = 1.0f - 2.0f * (x * x + z * z), m[5] = 2.0f * (y * z - w * x);
    m[6] = 2.0f * (x * z - w * y), m[7] = 2.0f * (y * z + w * x), m[8] = 1.0f - 2.0f * (x * x + y * y);
}

/* the present thread, after VideoOut took a frame for the TV: the TV buffer that holds it (the headset shows it while
 * no generator runs) */
static inline void vr_shown(int32_t b)
{
    __atomic_store_n(&g_vr_latest, b, __ATOMIC_RELEASE);
}

/* The headset's present queue. In VR mode the generated frames are not flipped into bus 0: the TV's port is the
 * system's in the 2-port layout, those flips fail, and their retries stall the game's flip hook (console
 * 2026-12-01: 84% of the frames real-only, GTA at ~6 real frames/s). The present thread queues a block's pairs
 * (vr_plan_block's frames, in order) and the VR thread shows the oldest at each refresh (vr_thread: one a refresh).
 * An empty queue holds the last pair, which leaves a frame of cushion against the game's jitter. Blocks that find
 * more than VR_CUSHION frames still queued VR_TRIM_BLOCKS times in a row drop the oldest, back to one: the latency
 * stays bounded. Trimming at once took turns with holds, 1 .. 3 a second each (simulated: a block's arrival moves
 * 8 ms against the refreshes, so the frames left queued go 0, 1, 2); after 30 in a row, 0.02 holds a second.
 *
 * Frame f's pair is drawn into eye slot f % VR_EYES (vr_record_pair) and drawn over by frame f + 7: at most 3 frames
 * a block puts that in the block three after f's at the earliest, which runs on the GPU 3 game frames after f's -
 * 62 ms at 45 fps, against the 55 ms a 3-frame block with a frame of cushion takes to show. Six slots, or slots by
 * (output set, kind), had their frames drawn over by the block two after, 46 .. 53 ms at 35 .. 40 fps: a later frame
 * shown between earlier ones ("rubberbanding", console 2026-12-01, once the queue had filled to 6 and stayed). A pair
 * whose slot a later frame has taken is dropped, not shown. Each entry carries its render pose: a pose per slot,
 * written when the next block was recorded, went out with the pairs still queued. Single producer (the present
 * thread), single consumer (the VR thread); a full queue drops its oldest. */
#define VR_QUEUE 6u
#define VR_CUSHION 1u      /* frames still queued when a block's arrive: more, VR_TRIM_BLOCKS times in a row, go */
#define VR_TRIM_BLOCKS 30u
static_assert(VR_QUEUE <= VR_EYES, "a queued pair's slot must not be drawn over by the frames queued after it");
struct vr_qe
{
    uint64_t frame; /* its number: its pair is in eye slot frame % VR_EYES */
    vr_pose pose;   /* the head pose it was drawn from: its render pose */
};
static vr_qe g_vr_queue[VR_QUEUE];
static volatile uint32_t g_vr_q_head = 0, g_vr_q_tail = 0;
static volatile uint64_t g_vr_drawn_end = 0; /* frames below this have run on the GPU (queued blocks) */
static uint64_t g_vr_q_dropped = 0, g_vr_q_holds = 0, g_vr_q_trims = 0, g_vr_q_stale = 0;
static uint64_t g_vr_late = 0, g_vr_vblank = 0; /* frames begun late for their refresh (vr_thread), the vblank count */

/* the oldest queued pair whose slot still holds it; false when none is queued */
static bool vr_dequeue(vr_qe *out)
{
    for (;;)
    {
        uint32_t h = __atomic_load_n(&g_vr_q_head, __ATOMIC_ACQUIRE);
        const uint32_t t = __atomic_load_n(&g_vr_q_tail, __ATOMIC_ACQUIRE);
        if (t == h)
            return false;
        const vr_qe e = g_vr_queue[h % VR_QUEUE];
        /* the producer drops the oldest of a full queue the same way: whoever moves the head owns the entry */
        if (!__atomic_compare_exchange_n(&g_vr_q_head, &h, h + 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            continue;
        if (e.frame + VR_EYES < __atomic_load_n(&g_vr_drawn_end, __ATOMIC_ACQUIRE))
        {
            g_vr_q_stale++;
            continue;
        }
        *out = e;
        return true;
    }
}

/* the present thread, once block seq has run: its frames first .. first + n - 1, in order, behind the cushion */
static void vr_enqueue_block(uint64_t seq, uint64_t first, uint32_t n)
{
    const vr_pose pose = g_vr_block_pose[seq & 7u];
    if (!n)
        return;
    __atomic_store_n(&g_vr_drawn_end, first + n, __ATOMIC_RELEASE);
    static uint32_t s_over = 0; /* blocks in a row that found more than VR_CUSHION frames queued */
    uint32_t h = __atomic_load_n(&g_vr_q_head, __ATOMIC_ACQUIRE);
    if (g_vr_q_tail - h <= VR_CUSHION)
        s_over = 0;
    else if (++s_over >= VR_TRIM_BLOCKS)
    {
        s_over = 0;
        while (g_vr_q_tail - h > VR_CUSHION)
            if (__atomic_compare_exchange_n(&g_vr_q_head, &h, h + 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            {
                g_vr_q_trims++;
                h++;
            }
    }
    for (uint32_t i = 0; i < n; i++)
    {
        const uint32_t t = g_vr_q_tail;
        uint32_t h = __atomic_load_n(&g_vr_q_head, __ATOMIC_ACQUIRE);
        while (t - h >= VR_QUEUE)
            if (__atomic_compare_exchange_n(&g_vr_q_head, &h, h + 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            {
                g_vr_q_dropped++;
                h++;
            }
        g_vr_queue[t % VR_QUEUE] = vr_qe{first + i, pose};
        __atomic_store_n(&g_vr_q_tail, t + 1u, __ATOMIC_RELEASE);
    }
}

/* the eye-pair pass, its buffer and its descriptor sets (after mvfg_init: it reads the generator's images) */
static void vr_stereo_init(VkDevice device, VmaAllocator allocator)
{
    if (!g_fg_ready)
    {
        flog(VR_LOG, "stereo: needs the motion-vector generator (not ready): flat only\n");
        return;
    }
    const VkDescriptorType CS = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, ST = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                           SB = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    const VkDescriptorType types[5] = {CS, ST, SB, SB, SB};
    VkDescriptorSetLayoutBinding b[5] = {};
    for (uint32_t i = 0; i < 5; i++)
    {
        b[i].binding = i;
        b[i].descriptorType = types[i];
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    lci.bindingCount = 5;
    lci.pBindings = b;
    VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(vr_stereo_push)};
    VkPipelineLayoutCreateInfo pci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pci.setLayoutCount = 1;
    pci.pSetLayouts = &g_vr_st_dsl;
    pci.pushConstantRangeCount = 1;
    pci.pPushConstantRanges = &range;
    VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = g_vrstereo_spv_words * 4u;
    smi.pCode = g_vrstereo_spv;
    VkShaderModule module = VK_NULL_HANDLE;
    bool ok = vkCreateDescriptorSetLayout(device, &lci, nullptr, &g_vr_st_dsl) == VK_SUCCESS &&
              vkCreatePipelineLayout(device, &pci, nullptr, &g_vr_st_layout) == VK_SUCCESS &&
              vkCreateShaderModule(device, &smi, nullptr, &module) == VK_SUCCESS;
    if (ok)
    {
        VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = module;
        ci.stage.pName = "main";
        ci.layout = g_vr_st_layout;
        ok = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &g_vr_st_pipe) == VK_SUCCESS;
    }
    /* the eye buffer: one dedicated host-visible allocation, so its mapping (= GPU address) is block aligned */
    const VkDeviceSize eye_bytes = (VkDeviceSize)VR_EYE_BYTES * VR_EYES;
    VkBuffer eye = VK_NULL_HANDLE;
    void *mapped = nullptr;
    if (ok)
    {
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = eye_bytes;
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        VmaAllocationCreateInfo aci = {};
        aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        VmaAllocation alloc = VK_NULL_HANDLE;
        VmaAllocationInfo info = {};
        ok = vmaCreateBuffer(allocator, &bci, &aci, &eye, &alloc, &info) == VK_SUCCESS && info.pMappedData &&
             ((uintptr_t)info.pMappedData & 0xffu) == 0;
        mapped = info.pMappedData;
    }
    /* the landing marks: written by phase 0 (one thread per depth texel) and read by phase 1, which clears each as it
     * reads it (so whatever the memory holds is gone after the first frame). GPU memory: the atomics would cross to
     * the CPU's side otherwise. The driver's in-stream barrier between compute dispatches orders the phases, as it
     * does the generator's passes */
    if (ok)
    {
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = VR_LAND_BYTES;
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        VmaAllocationCreateInfo aci = {};
        aci.usage = VMA_MEMORY_USAGE_GPU_ONLY;
        VmaAllocation alloc = VK_NULL_HANDLE;
        ok = vmaCreateBuffer(allocator, &bci, &aci, &g_vr_land, &alloc, nullptr) == VK_SUCCESS;
    }
    VkDescriptorPool pool = VK_NULL_HANDLE;
    if (ok)
    {
        VkDescriptorPoolSize ps[3] = {{CS, 7}, {ST, 7}, {SB, 21}};
        VkDescriptorPoolCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = 7;
        ci.poolSizeCount = 3;
        ci.pPoolSizes = ps;
        ok = vkCreateDescriptorPool(device, &ci, nullptr, &pool) == VK_SUCCESS;
    }
    auto make_set = [&](VkImageView src, VkImageView depth) {
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &g_vr_st_dsl;
        VkDescriptorSet s = VK_NULL_HANDLE;
        if (!src || !depth || vkAllocateDescriptorSets(device, &ai, &s) != VK_SUCCESS)
            return (VkDescriptorSet)VK_NULL_HANDLE;
        fg_writer w;
        w.begin(s);
        w.image(CS, src, g_fg_sampler);
        w.image(ST, depth);
        w.buffer(eye, eye_bytes);
        w.buffer(g_fg_tags, 64);
        w.buffer(g_vr_land, VR_LAND_BYTES);
        w.commit(device);
        return s;
    };
    for (int g = 0; ok && g < 2; g++)
        for (int t = 0; ok && t < 2; t++)
            ok = (g_vr_st_gen[g][t] = make_set(g_backend->OutputView((uint32_t)g, (uint32_t)t), g_fg_lvl[g][0])) != nullptr;
    for (int r = 0; ok && r < 3; r++)
        ok = (g_vr_st_real[r] = make_set(g_backend->FrameView((uint64_t)r), g_fg_dil)) != nullptr;
    if (ok)
        g_vr_eye = (uint8_t *)mapped;
    flog(VR_LOG, "stereo: pass + %llu MiB eye buffer at %p + 7 sets -> %s\n", (unsigned long long)(eye_bytes >> 20), mapped,
         ok ? "ready (eye pairs while VR is on and mvfg runs)" : "FAILED: flat only");
    { /* the headroom for larger eye images: the largest free direct-memory block left, 2 MiB aligned (the two out
       * words in either order: the size and the block's address) */
        uint64_t a = 0, b = 0;
        const int32_t rc = sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), 0x200000, &a, &b);
        flog(VR_LOG, "stereo: direct memory %lld MiB in all; largest free block: rc 0x%08x, out words 0x%llx 0x%llx\n",
             (long long)(sceKernelGetDirectMemorySize() >> 20), (unsigned)rc, (unsigned long long)a, (unsigned long long)b);
    }
}

/* ---- the headset's frames at its refresh times ----
 * Each game frame's block gives the headset the frames that fall on its refresh grid, at their exact times: a
 * cursor walks content time (the worker's frame times) one refresh period at a time, and each grid point between
 * the last real frame (t = 0) and this one (t = 1) is a frame generated at that t, or the real frame within 3% of
 * t = 1. A fixed 1/3, 2/3, 1 gave 3 frames a game frame whatever its time: below 40 fps at 120 Hz too few, each
 * missing one a repeat ("choppy between 30 and 40, smooth at 40", console 2026-12-01). At most 3 a block (the
 * generator's round makes 2, a second round the third): 90 Hz covers 30 to 45 fps, 120 Hz 40 to 60; slower, a
 * block drops its extra grid points (a hitch each). */
struct vr_plan
{
    uint32_t n; /* frames, in order */
    float t[3]; /* their times; 1 = the real frame */
};
static uint64_t g_vr_cursor = 0, g_vr_last_block = 0;
static uint64_t g_vr_plan_resets = 0, g_vr_plan_skips = 0, g_vr_plan_locked = 0, g_vr_plan_n[4] = {0, 0, 0, 0};

static inline bool vr_active(void)
{
    return g_vr_mode_on && g_vr_output && g_vr_eye && g_vr_land && g_fg_on;
}

static vr_plan vr_plan_block(uint64_t now)
{
    vr_plan p = {};
    const uint64_t b0 = g_vr_last_block, period = NS_TO_TSC(1000000000ull / g_vr_hz);
    g_vr_last_block = now;
    if (!b0 || now <= b0 || TSC_NS(b0, now) > 200000000ull)
    { /* the first block, or after a pause: the real frame, and the grid starts a period after it */
        g_vr_plan_resets++;
        g_vr_cursor = now + period;
        p.n = 1;
        p.t[0] = 1.0f;
        g_vr_plan_n[1]++;
        return p;
    }
    if (g_vr_cursor <= b0)
        g_vr_cursor = b0 + 1u;
    const double span = (double)(now - b0);
    {   /* a frame a whole number of refreshes long (within 3%: the game held to a rate the refresh divides,
         * vr_output_start): the grid moves onto the real frames - generated ones a refresh apart before the real one,
         * so a real frame shows every block and no second round runs */
        const double k = span / (double)period, kr = floor(k + 0.5);
        if (kr >= 1.0 && kr <= 3.0 && fabs(k - kr) < 0.03 * kr)
        {
            p.n = (uint32_t)kr;
            for (uint32_t i = 0; i < p.n; i++)
                p.t[i] = i + 1u == p.n ? 1.0f : (float)(1.0 - (double)(p.n - 1u - i) * (double)period / span);
            g_vr_cursor = now + period;
            g_vr_plan_locked++;
            g_vr_plan_n[p.n]++;
            return p;
        }
    }
    while (g_vr_cursor <= now && p.n < 3u)
    {
        const float t = (float)((double)(g_vr_cursor - b0) / span);
        p.t[p.n++] = t > 0.97f ? 1.0f : t;
        g_vr_cursor += period;
    }
    if (g_vr_cursor <= now)
    { /* more than 3 grid points in this frame: the rest are dropped */
        g_vr_plan_skips++;
        while (g_vr_cursor <= now)
            g_vr_cursor += period;
    }
    g_vr_plan_n[p.n]++;
    return p;
}

/* this block's push constants (vr_record_begin), shared by its pairs (vr_record_pair), and the next frame's number */
static vr_stereo_push g_vr_block_pc;
static uint64_t g_vr_next_frame = 0;

/* the worker, in the generator's block after its round (has_gens), VR mode on: the window's size, the head pose the
 * block's pairs are drawn from, and their push constants. True when the pairs can be recorded. Always eye pairs
 * while mvfg runs: with no baseline (flat) the pair is the same picture twice (k = 0), which keeps the 10-bit unpack
 * in one place - the TV buffers, registered as RGBA8, would show packed 2:10:10:10 words as rainbow colours. */
static bool vr_record_begin(uint64_t seq)
{
    const float ipd = g_vr_ipd_mm;
    if (!vr_active())
        return false;
    /* `auto`: the window spans the game camera's own field of view, so everything shows at its true angular size
     * (the upscaler's input +0x48, FSR2's vertical field of view, radians; 16:9) */
    float tw = g_vr_tan;
    if (g_vr_tan_auto && g_fg_block_vfov > 0.2f && g_fg_block_vfov < 3.0f)
    {
        tw = fminf(3.0f, tanf(0.5f * g_fg_block_vfov) * (16.0f / 9.0f));
        g_vr_tan = tw;
        static float s_logged_tw = 0.0f;
        static uint32_t s_logs = 0;
        if (fabsf(tw - s_logged_tw) > 0.01f * tw && s_logs < 40)
        {
            s_logs++;
            s_logged_tw = tw;
            flog(VR_LOG, "window: auto, the game's field of view %.1f degrees tall -> half-width tangent %.3f (%.0f "
                 "degrees wide)\n", (double)(g_fg_block_vfov * 57.29578f), (double)tw,
                 (double)(2.0f * atanf(tw) * 57.29578f));
        }
    }
    /* the head pose the pairs are drawn from (and submitted with), about when they show; the window turns after it */
    vr_pose head;
    if (vr_head_pose(sceKernelGetProcessTime() + VR_RENDER_AHEAD_US, &head))
        vr_window_follow(head.quat, tw);
    else
    { /* none: drawn from the window's facing, the reprojection turns it (step 1's way) */
        memset(&head, 0, sizeof(head));
        vr_window_quat(head.quat);
    }
    vr_stereo_push pc = {};
    pc.seq = (uint32_t)seq;
    pc.rw = g_fg_block_rw;
    pc.rh = g_fg_block_rh;
    pc.sx = (float)FG_OW / (float)pc.rw;
    pc.sy = (float)FG_OH / (float)pc.rh;
    pc.near_z = g_fg_block_near;
    /* an eye's focal length in eye pixels (1920 across the window's 2 x tangent) x the baseline in metres */
    pc.k = ipd > 0.0f ? (float)(VR_FRAME_W / 4u) / tw * (ipd * 0.001f) : 0.0f;
    pc.cap = VR_DISPARITY_CAP;
    pc.flags = (g_fg_hdr ? 1u : 0u) | (g_fg_hud_mask ? 2u : 0u);
    pc.tw = tw;
    pc.fov[0] = g_vr_fov[0];
    pc.fov[1] = g_vr_fov[1];
    pc.fov[2] = g_vr_fov[0]; /* the right eye's temple is on its image's right */
    pc.fov[3] = g_vr_fov[1]; /* and its nose on the left */
    pc.fov[4] = g_vr_fov[2];
    pc.fov[5] = g_vr_fov[3];
    pc.sharp = g_vr_sharp;
    { /* head to window: the window's rotation transposed, after the head's */
        float wq[4], rw[9], rh[9];
        vr_window_quat(wq);
        vr_quat_matrix(wq, rw);
        vr_quat_matrix(head.quat, rh);
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++)
                pc.rot[i * 3 + j] = rw[0 * 3 + i] * rh[0 * 3 + j] + rw[1 * 3 + i] * rh[1 * 3 + j] + rw[2 * 3 + i] * rh[2 * 3 + j];
    }
    g_vr_block_pc = pc;
    g_vr_block_pose[seq & 7u] = head;
    g_vr_stereo_blocks++;
    return true;
}

/* the next frame's eye pair, into its slot (frame % VR_EYES): from generated frame `gen` (its output image and
 * per-time depth: read before the generator's next round overwrites them), or the real frame (gen < 0: its ring
 * image and the dilated snapshot). Its number. */
static uint64_t vr_record_pair(VkCommandBuffer cmd, uint32_t target, int gen)
{
    const uint64_t frame = g_vr_next_frame++;
    vr_stereo_push pc = g_vr_block_pc;
    VkDescriptorSet set = gen >= 0 ? g_vr_st_gen[gen][target & 1u] : g_vr_st_real[g_fg_block_count % 3];
    pc.slot = (uint32_t)(frame % VR_EYES);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_vr_st_pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_vr_st_layout, 0, 1, &set, 0, nullptr);
    /* the marks are this frame's: written (one thread per depth texel), read by the warp, cleared */
    pc.phase = 0;
    vkCmdPushConstants(cmd, g_vr_st_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, (pc.rw + 7u) / 8u, (pc.rh + 7u) / 8u, 1);
    pc.phase = 1;
    vkCmdPushConstants(cmd, g_vr_st_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, VR_EYE_TEX_W / 8u, VR_FRAME_H / 8u, 1);
    pc.phase = 2;
    vkCmdPushConstants(cmd, g_vr_st_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, VR_FRAME_W / 8u, VR_FRAME_H / 8u, 1);
    return frame;
}

/* the lowest segment of sysmodule `id`, if it is `file` and the anchor text sits in one of its readable segments */
static uintptr_t vr_module_base(uint32_t id, const char *file, uint32_t anchor, const char *text)
{
    int32_t h = -1;
    const int32_t hrc = sceSysmoduleGetModuleHandleInternal(id, &h);
    vr_module_info mi;
    memset(&mi, 0, sizeof(mi));
    mi.size = sizeof(mi);
    const int32_t irc = hrc == 0 ? sceKernelGetModuleInfo(h, &mi) : -1;
    uintptr_t base = 0;
    bool ok = false;
    if (irc == 0 && strcmp(mi.name, file) == 0)
    {
        for (uint32_t s = 0; s < mi.nseg && s < 4; s++)
            if (!base || mi.seg[s].addr < base)
                base = (uintptr_t)mi.seg[s].addr;
        const uintptr_t want = base + anchor;
        const size_t len = strlen(text) + 1;
        for (uint32_t s = 0; s < mi.nseg && s < 4; s++)
        {
            const uintptr_t lo = (uintptr_t)mi.seg[s].addr, hi = lo + mi.seg[s].size;
            if (want >= lo && want + len <= hi && (mi.seg[s].prot & 1))
                ok = memcmp((const void *)want, text, len) == 0;
        }
    }
    flog(VR_LOG, "sysmodule 0x%x: handle rc 0x%08x h 0x%x, info rc 0x%08x name %.64s base %p -> anchor %s\n", id,
         (unsigned)hrc, (unsigned)h, (unsigned)irc, mi.name, (void *)base, ok ? "ok" : "NOT FOUND");
    return ok ? base : 0;
}

/* direct memory for the VR runtime (HLA's direct_alloc), zeroed */
static void *vr_alloc(uint64_t size, uint64_t align)
{
    size = (size + 0xffffu) & ~UINT64_C(0xffff);
    if (align < 0x10000)
        align = 0x10000;
    int64_t phys = -1;
    void *va = nullptr;
    const int32_t arc = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), size, align, 12, &phys);
    const int32_t mrc = arc == 0 ? sceKernelMapDirectMemory(&va, size, 0x33, 0, phys, align) : -1;
    flog(VR_LOG, "alloc %llu MiB align 0x%llx: alloc 0x%08x map 0x%08x at %p\n", (unsigned long long)(size >> 20),
         (unsigned long long)align, (unsigned)arc, (unsigned)mrc, va);
    if (arc != 0 || mrc != 0 || !va)
        return nullptr;
    memset(va, 0, size);
    ps5vk_flush_cpu_cache(va, size);
    return va;
}

static bool vr_bind(void)
{
    if (g_vr.hmd2_base && g_vr.trk_base)
        return true;
    const int32_t r1 = sceSysmoduleLoadModule(0x12a);
    const int32_t r2 = sceSysmoduleLoadModule(0x12b);
    const uintptr_t hb = vr_module_base(0x12a, "libSceHmd2.sprx", HMD2_ANCHOR, HMD2_ANCHOR_TEXT);
    const uintptr_t tb = vr_module_base(0x12b, "libSceVrTracker2.sprx", TRK_ANCHOR, TRK_ANCHOR_TEXT);
    flog(VR_LOG, "load Hmd2 0x%08x VrTracker2 0x%08x; bases %p %p (anchors checked)\n", (unsigned)r1, (unsigned)r2,
         (void *)hb, (void *)tb);
    if (!hb || !tb)
        return false;
    g_vr.init = (int (*)(const void *))(hb + HMD2_INITIALIZE);
    g_vr.open = (int (*)(int32_t, int32_t, int32_t, const void *))(hb + HMD2_OPEN);
    g_vr.get_fov = (int (*)(float *))(hb + HMD2_GET_FOV);
    g_vr.rep_qbuf = (vr_size_align (*)(void))(hb + HMD2_REP_QUERY_BUFFER);
    g_vr.rep_qdisp = (vr_size_align (*)(void))(hb + HMD2_REP_QUERY_DISPLAY);
    g_vr.rep_init = (int (*)(const void *, const void *))(hb + HMD2_REP_INITIALIZE);
    g_vr.rep_enable = (int (*)(uint64_t))(hb + HMD2_REP_ENABLE);
    g_vr.rep_disable = (int (*)(void))(hb + HMD2_REP_DISABLE);
    g_vr.rep_begin = (int (*)(uint64_t))(hb + HMD2_REP_BEGIN);
    g_vr.rep_predict = (int (*)(uint64_t, uint64_t *))(hb + HMD2_REP_PREDICT);
    g_vr.rep_set_param = (int (*)(uint32_t, uint64_t, const void *, const void *))(hb + HMD2_REP_SET_PARAM);
    g_vr.device_start = (int (*)(uint64_t, uint64_t))(hb + HMD2_DEVICE_START);
    g_vr.trk_query = (int (*)(const void *, void *))(tb + TRK_QUERY_MEMORY);
    g_vr.trk_init = (int (*)(const void *))(tb + TRK_INITIALIZE);
    g_vr.trk_register = (int (*)(int32_t, int32_t))(tb + TRK_REGISTER_DEVICE);
    g_vr.trk_result = (int (*)(const void *, void *))(tb + TRK_GET_RESULT);
    g_vr.hmd2_base = hb;
    g_vr.trk_base = tb;
    return true;
}

/* Hmd2 open; tracker + reprojection. Returns the new state. */
static int vr_init(void)
{
    if (!vr_bind())
        return VR_FAILED;
    uint8_t initp[16];
    memset(initp, 0, sizeof(initp));
    const int irc = g_vr.init(initp); /* 0x8a720001 = already initialised (a retry after no headset) */
    if (irc != 0 && irc != (int)0x8a720001)
    {
        flog(VR_LOG, "sceHmd2Initialize 0x%08x (0x8a72001f: the title is not a VR app - appinfo.db attribute3)\n",
             (unsigned)irc);
        return VR_FAILED;
    }
    float fov[16];
    memset(fov, 0, sizeof(fov));
    const int frc = g_vr.get_fov(fov);
    if (frc == 0 && fov[0] > 0.5f && fov[1] > 0.5f && fov[2] > 0.5f && fov[3] > 0.5f)
        memcpy(g_vr_fov, fov, sizeof(g_vr_fov));
    int32_t user = -1;
    const int32_t urc = sceUserServiceGetForegroundUser(&user);
    int hmd = g_vr.open(user, 0, 0, nullptr);
    if (hmd == VR_NO_DEVICE && *(volatile int32_t *)(g_vr.hmd2_base + HMD2_CMD_FD) == -1)
    {
        /* Hmd2 was loaded before the headset came up: its module start opens the devices only once */
        const int drc = g_vr.device_start(0, 0);
        g_vr_device_restarts++;
        hmd = g_vr.open(user, 0, 0, nullptr);
        flog(VR_LOG, "Hmd2 devices were closed: device start 0x%08x, cmd fd %d, open again 0x%08x\n", (unsigned)drc,
             *(volatile int32_t *)(g_vr.hmd2_base + HMD2_CMD_FD), (unsigned)hmd);
    }
    g_vr.hmd = hmd;
    flog(VR_LOG, "init 0x%08x fov 0x%08x (%.3f %.3f %.3f %.3f) user 0x%08x (rc 0x%08x) open 0x%08x\n", (unsigned)irc,
         (unsigned)frc, (double)fov[0], (double)fov[1], (double)fov[2], (double)fov[3], (unsigned)user, (unsigned)urc,
         (unsigned)hmd);
    if (hmd < 0)
        return VR_IDLE; /* no headset (yet): tried again while the flag exists */

    /* the tracker */
    uint32_t qparam[8], qout[8];
    memset(qparam, 0, sizeof(qparam));
    memset(qout, 0, sizeof(qout));
    qparam[0] = 0x20;
    const int qrc = g_vr.trk_query(qparam, qout);
    void *twork = qrc == 0 ? vr_alloc(qout[1], qout[2]) : nullptr;
    int trc = -1, rrc = -1;
    if (twork)
    {
        uint8_t ip[0x48];
        memset(ip, 0, sizeof(ip));
        *(uint32_t *)(ip + 0x00) = 0x48;
        *(int32_t *)(ip + 0x08) = 700;
        *(int32_t *)(ip + 0x0c) = 700;
        *(uint64_t *)(ip + 0x10) = 0x1f00;
        *(uint64_t *)(ip + 0x18) = 0x1f00;
        *(void **)(ip + 0x20) = twork;
        *(uint32_t *)(ip + 0x28) = qout[1];
        *(uint32_t *)(ip + 0x2c) = qout[2];
        trc = g_vr.trk_init(ip);
        if (trc == 0)
            rrc = g_vr.trk_register(0, hmd);
    }
    flog(VR_LOG, "tracker: query 0x%08x (%u bytes, align 0x%x) init 0x%08x register 0x%08x\n", (unsigned)qrc, qout[1],
         qout[2], (unsigned)trc, (unsigned)rrc);
    if (trc != 0 || rrc != 0)
        return VR_FAILED;

    /* the reprojection */
    const vr_size_align wb = g_vr.rep_qbuf(), db = g_vr.rep_qdisp();
    void *const work = vr_alloc(wb.size, wb.align);
    void *const disp = work ? vr_alloc(db.size, db.align) : nullptr;
    int prc = -1;
    if (disp)
    {
        uint8_t rp[72];
        memset(rp, 0, sizeof(rp));
        *(void **)(rp + 0x00) = work;
        *(void **)(rp + 0x08) = disp;
        *(uint32_t *)(rp + 0x10) = 256;
        *(int32_t *)(rp + 0x14) = 0x1f00;
        *(uint32_t *)(rp + 0x18) = 1;
        prc = g_vr.rep_init(rp, nullptr);
    }
    flog(VR_LOG, "reprojection: work %llu display %llu bytes, init 0x%08x\n", (unsigned long long)wb.size,
         (unsigned long long)db.size, (unsigned)prc);
    return prc == 0 ? VR_READY : VR_FAILED;
}

/* the words ps5vk writes for an RGBA8 image (ps5vk_draw.c ps5vk_write_image_descriptor): 2D, one level; tiled = the
 * colour target's SW_MODE 27 (64KB_R_X), else linear (rows of w texels: w a multiple of 64) */
static void vr_tsharp(uint32_t *o, uint64_t gpu, uint32_t w, uint32_t h, bool tiled, bool swap_rb)
{
    memset(o, 0, 32);
    o[0] = (uint32_t)(gpu >> 8);
    o[1] = (56u << 20) | (((w - 1u) & 3u) << 30) | (uint32_t)(gpu >> 40);
    o[2] = ((w - 1u) >> 2) | ((h - 1u) << 14) | 0x80000000u;
    const uint32_t dst_sel = swap_rb ? (6u | (5u << 3) | (4u << 6) | (7u << 9)) : 0x0facu;
    o[3] = (tiled ? 0x91b00000u : 0x90000000u) | dst_sel;
    o[5] = 0x00400000u;
}

static bool vr_av_gate(bool restore);

static void vr_output_stop(void)
{
    if (!g_vr_output)
        return;
    const int drc = g_vr.rep_disable();
    int urc = 0;
    for (int i = 0; i < 50; i++)
    {
        urc = sceVideoOutUnregisterBuffers(g_vr_vh, 0);
        if (urc != VO_BUSY)
            break;
        usleep(10000);
    }
    const int crc = sceVideoOutClose(g_vr_vh);
    flog(VR_LOG, "output stopped: disable 0x%08x unregister 0x%08x close 0x%08x (frames %llu ok %llu)\n",
         (unsigned)drc, (unsigned)urc, (unsigned)crc, (unsigned long long)g_vr_frames, (unsigned long long)g_vr_ok);
    g_vr_vh = -1;
    g_vr_output = false;
    g_vr_mode_on = false;
    g_vr_game_period = 0;
    vr_av_gate(true);
}

/* Gate B (VR-DESIGN.md §6 step 1): SceSysAvControl.elf decides which process may take the headset. EnableVrMode
 * asks it for layout 0 and, for a title whose TV output is not the default format (GTA: 4K HDR 120 Hz), one test
 * falls through into "hdmi output is not default format" (0x802a000b, which VideoOut reports as 0x80290019); with
 * three small changes to its code (the loader's av_gate_service has them; two sites are Ghost-VR's) the call
 * returns 0. This module has no kernel runtime, so it asks the loader: VR_AV_REQ "1" = patched, "0" = the service's
 * own bytes; the loader answers in VR_AV_ACK ("1" / "0" done, "x" refused). True when it confirmed in time. */
#define VR_AV_REQ "/data/gta6-fg-vr-av"
#define VR_AV_ACK "/data/gta6-fg-vr-av-ok"

static bool vr_av_gate(bool restore)
{
    const char want = restore ? '0' : '1';
    int fd = open(VR_AV_ACK, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd >= 0)
    {
        const char waiting = 'w';
        (void)!write(fd, &waiting, 1);
        close(fd);
    }
    fd = open(VR_AV_REQ, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd < 0)
    {
        flog(VR_LOG, "av gate: cannot write %s\n", VR_AV_REQ);
        return false;
    }
    (void)!write(fd, &want, 1);
    close(fd);
    const uint64_t t0 = sceKernelGetProcessTime();
    for (char a = 0;;)
    {
        fd = open(VR_AV_ACK, O_RDONLY);
        if (fd >= 0)
        {
            (void)!read(fd, &a, 1);
            close(fd);
        }
        if (a == want)
            break;
        if (a == 'x' || sceKernelGetProcessTime() - t0 > 20000000u)
        {
            /* the loader serves the request from its wait loop, which starts once its launch handling is over:
             * console 2026-12-01, 3 s was too short */
            flog(VR_LOG, "av gate: the loader did not %s the AV service (answer '%c': %s)\n", restore ? "restore" : "patch",
                 a ? a : '-', a ? "refused" : "none in 20 s");
            return false;
        }
        usleep(20000);
    }
    flog(VR_LOG, "av gate: the loader %s the AV service after %llu ms\n", restore ? "restored" : "patched",
         (unsigned long long)((sceKernelGetProcessTime() - t0) / 1000u));
    return true;
}

static float vr_read_number(const char *path, float dflt, float lo, float hi); /* below */

static bool vr_output_start(void)
{
    struct stat st;
    const bool swap_rb = stat(VR_SWAPRB_FLAG, &st) == 0;
    g_vr_hz = vr_read_number(VR_HZ_FLAG, 90.0f, 90.0f, 120.0f) >= 119.0f ? 120u : 90u;
    const uint64_t vr_mode = g_vr_hz == 120u ? VR_MODE_120HZ : VR_MODE_90HZ;
    vr_av_gate(false); /* without it EnableVrMode is refused (0x80290019) and the headset stays cinematic */
    const int erc = g_vr.rep_enable(vr_mode);
    g_vr_mode_on = erc == 0;
    const uint64_t t_vr = sceKernelGetProcessTime();
    const int32_t vh = sceVideoOutOpen(0xff, 32, 0, nullptr);
    if (vh < 0)
    {
        flog(VR_LOG, "output: EnableVrMode 0x%08x, VideoOut bus 32 open 0x%08x\n", (unsigned)erc, (unsigned)vh);
        g_vr.rep_disable();
        g_vr_mode_on = false;
        vr_av_gate(true);
        return false;
    }
    memset(g_vr_layer, 0, sizeof(g_vr_layer));
    memset(g_vr_sets, 0, sizeof(g_vr_sets));
    memset(g_vr_bufs, 0, sizeof(g_vr_bufs));
    const int nbuf = g_vr_eye ? VR_NBUF : VR_EYE_BASE;
    for (int b = 0; b < nbuf; b++)
    {
        const bool eye = b >= VR_EYE_BASE;
        const uint64_t gpu = eye ? (uint64_t)(uintptr_t)(g_vr_eye + (size_t)(b - VR_EYE_BASE) * VR_EYE_BYTES)
                                 : g_our_bufs[b];
        *(uint32_t *)g_vr_layer[b] = 0x10;
        vr_tsharp((uint32_t *)(g_vr_layer[b] + 0x04), gpu, eye ? VR_EYE_TEX_W : VR_FRAME_W, VR_FRAME_H, !eye, swap_rb);
        vr_tsharp((uint32_t *)(g_vr_layer[b] + 0x24), gpu, eye ? VR_EYE_TEX_W : VR_FRAME_W, VR_FRAME_H, !eye, swap_rb);
        g_vr_sets[b].layers = g_vr_layer[b];
        g_vr_sets[b].count = 1;
        g_vr_bufs[b].data = &g_vr_sets[b];
    }
    memset(g_vr_attr, 0, sizeof(g_vr_attr));
    sceVideoOutSetBufferAttribute2(g_vr_attr, UINT64_C(0x8000000000000000), 0, VR_FRAME_W, VR_FRAME_H, 0, 0, 0);
    const int32_t rrc = sceVideoOutRegisterBuffers2(vh, 0, 0, g_vr_bufs, nbuf, g_vr_attr, 0x10, nullptr);
    const int32_t crc = rrc == 0 ? sceVideoOutConfigureOutput(vh, vr_mode, nullptr, nullptr, 0) : -1;
    {
        const float hz = (float)g_vr_hz, fps = vr_read_number(VR_FPS_FLAG, hz / 3.0f, 20.0f, hz);
        const float use = fps > 0.0f ? fps : hz / 3.0f;
        g_vr_game_period = crc == 0 ? NS_TO_TSC((uint64_t)(1e9f / use)) : 0;
        flog(VR_LOG, "output: %u Hz, the game held to %.1f fps\n", (unsigned)g_vr_hz, (double)use);
    }
    flog(VR_LOG,
         "output: EnableVrMode 0x%08x, bus 32 handle %d, register %d buffers 0x%08x configure 0x%08x, TV buffers %p %p %p "
         "%p, eye pairs %p%s\n",
         (unsigned)erc, (int)vh, nbuf, (unsigned)rrc, (unsigned)crc, (void *)g_our_bufs[0], (void *)g_our_bufs[1],
         (void *)g_our_bufs[2], (void *)g_our_bufs[3], (void *)g_vr_eye, swap_rb ? ", red/blue swapped" : "");
    if (rrc != 0)
    {
        sceVideoOutClose(vh);
        g_vr.rep_disable();
        g_vr_mode_on = false;
        vr_av_gate(true);
        return false;
    }
    /* Hmd2's queue wedges for the rest of the process when flipped before the headset's display scans out: the
     * USB-C link retrains for about a second after EnableVrMode. The bus-32 vblank count is no proof of that (it
     * ticks in 20 ms even when VR mode never engaged), so besides waiting for it, at least VR_SETTLE_US must have
     * passed since EnableVrMode (console 2026-12-01: without this, 10 flips went in and every BeginFrame after
     * was queue-full). */
    uint64_t vst[32];
    const uint64_t t0 = sceKernelGetProcessTime();
    uint64_t first = ~UINT64_C(0), seen = 0;
    while (sceKernelGetProcessTime() - t0 < 5000000u)
    {
        memset(vst, 0, sizeof(vst));
        if (sceVideoOutGetVblankStatus(vh, vst) == 0)
        {
            if (first == ~UINT64_C(0))
                first = vst[0];
            seen = vst[0] - first;
            if (seen >= 3)
                break;
        }
        usleep(5000);
    }
    flog(VR_LOG, "output: VR-port vblanks %llu after %llu ms", (unsigned long long)seen,
         (unsigned long long)((sceKernelGetProcessTime() - t0) / 1000u));
    while (sceKernelGetProcessTime() - t_vr < VR_SETTLE_US)
        usleep(5000);
    flog(VR_LOG, "; first flip %llu ms after EnableVrMode\n",
         (unsigned long long)((sceKernelGetProcessTime() - t_vr) / 1000u));
    g_vr_vh = vh;
    g_vr_output = true;
    g_vr_starts++;
    return true;
}

/* one VR frame: the latest frame, a 16:9 window straight ahead - its eye pair (the TV buffer only while no
 * generator runs) */

/* Hmd2's ring of frames in flight (13.60): ten entries under Hmd2 + 0xc0440 + 0x3f28. BeginFrame (+0x14f00) adds
 * one and answers 0x8a72001a when the ring is full and the frame is not in it; +0x15270 ends every frame up to the
 * one named, and Hmd2's flip processing is the only caller. Frames it has consumed (entry state 2) but not ended
 * stay for good, and ten of them wedge BeginFrame: full means head == tail, the end routine's own "empty" test,
 * so it returns 0 having popped nothing (console 2026-12-01: wedged after 4 s in one session, after 20 minutes in
 * the next, after 40 s in the third). BeginFrame full for 20 ms: the ring is emptied here under Hmd2's mutex; the
 * frames in it were shown or dropped long before. */
struct vr_hmd2_ring
{
    uint8_t pad[0xd7f0];
    uintptr_t entries;
    int32_t size, count, head, tail;
};
#define HMD2_RING_CONTEXT (0xc0440u + 0x3f28u)
#define HMD2_RING_MUTEX 0xd848u
#define HMD2_MUTEX_LOCK 0x67b70u /* Hmd2's imports of the libc mutex calls, the ones its ring routines make */
#define HMD2_MUTEX_UNLOCK 0x67b90u
#define HMD2_ENTRY_BYTES 0x1590u
#define HMD2_ENTRY_STATE 0x20u /* 0 begun, 1 submitted, 2 consumed */
static uint64_t g_vr_releases = 0;
static uint64_t g_vr_release_log = 0; /* process time of the last log line */

static void vr_ring_release(void)
{
    uint8_t *const ring = (uint8_t *)(g_vr.hmd2_base + HMD2_RING_CONTEXT);
    void (*const lock)(void *) = (void (*)(void *))(g_vr.hmd2_base + HMD2_MUTEX_LOCK);
    void (*const unlock)(void *) = (void (*)(void *))(g_vr.hmd2_base + HMD2_MUTEX_UNLOCK);
    struct vr_hmd2_ring *const r = (struct vr_hmd2_ring *)ring;
    lock(ring + HMD2_RING_MUTEX);
    unsigned states[3] = {0, 0, 0};
    const uint8_t *const e = (const uint8_t *)r->entries;
    for (int32_t i = 0; e && i < r->count && i < r->size; i++)
    {
        const uint32_t s = *(const uint32_t *)(e + (size_t)((r->head + i) % r->size) * HMD2_ENTRY_BYTES + HMD2_ENTRY_STATE);
        if (s < 3)
            states[s]++;
    }
    const int32_t count = r->count;
    r->tail = r->head;
    r->count = 0;
    unlock(ring + HMD2_RING_MUTEX);
    g_vr_releases++;
    const uint64_t now = sceKernelGetProcessTime();
    if (now - g_vr_release_log < 1000000u)
        return; /* the compositor is away: one line a second while the releases repeat */
    g_vr_release_log = now;
    flog(VR_LOG, "vr: BeginFrame full for 20 ms -> emptied the ring: %d frames (begun %u, submitted %u, consumed %u); "
         "release %llu\n",
         (int)count, states[0], states[1], states[2], (unsigned long long)g_vr_releases);
}

static void vr_frame(uint64_t frame)
{
    g_vr_frames++;
    static vr_qe s_last = {}; /* the pair on show: its render pose */
    if (vr_dequeue(&s_last))
        __atomic_store_n(&g_vr_latest, VR_EYE_BASE + (int32_t)(s_last.frame % VR_EYES), __ATOMIC_RELEASE);
    else
        g_vr_q_holds += g_fg_on;
    const int32_t b = __atomic_load_n(&g_vr_latest, __ATOMIC_ACQUIRE);
    /* while mvfg runs only eye pairs go to the headset: the TV buffers hold packed 10-bit words behind an RGBA8
     * descriptor (rainbow), and the first flips with them were the last Hmd2 retired (console 2026-12-01: 10 ok,
     * then queue-full for the rest of the process) */
    if (b < 0 || (b < VR_EYE_BASE && g_fg_on))
    {
        g_vr_no_frame++;
        return;
    }
    int rb = g_vr.rep_begin(frame);
    for (int t = 0; rb == VR_QUEUE_FULL && t < 60; t++)
    {
        if (t == 20)
            vr_ring_release(); /* full for 20 ms: the queue is wedged, not busy */
        g_vr_queue_full++;
        usleep(1000);
        rb = g_vr.rep_begin(frame);
    }
    g_vr_last_begin_rc = rb;
    if (rb != 0)
    {
        g_vr_begin_fails++;
        return;
    }
    uint64_t disp = 0;
    (void)g_vr.rep_predict(frame, &disp);
    if (!disp)
        disp = sceKernelGetProcessTime() + 20000u;
    const float tw = g_vr_tan, th = tw * (9.0f / 16.0f);
    const bool pair = b >= VR_EYE_BASE;
    /* an eye pair covers the headset's whole field of view (the window inside it, black around); a TV buffer is the
     * window itself. Tangents: temple, nose, up, down, the right eye's mirrored */
    const float tan_l[4] = {pair ? g_vr_fov[0] : tw, pair ? g_vr_fov[1] : tw, pair ? g_vr_fov[2] : th, pair ? g_vr_fov[3] : th};
    const float tan_r[4] = {pair ? g_vr_fov[1] : tw, pair ? g_vr_fov[0] : tw, pair ? g_vr_fov[2] : th, pair ? g_vr_fov[3] : th};
    const uint32_t ew = pair ? VR_FRAME_W / 2u : VR_FRAME_W; /* one eye's rectangle of the texture */
    g_vr_stereo_frames += pair;

    uint8_t lp[0x148];
    memset(lp, 0, sizeof(lp));
    uint32_t *const u = (uint32_t *)lp;
    u[0x00 / 4] = 0x10;
    const uint32_t tw_tex = pair ? VR_EYE_TEX_W : VR_FRAME_W; /* an eye pair's texture is the wider one */
    u[0x08 / 4] = tw_tex; /* the texture */
    u[0x0c / 4] = VR_FRAME_H;
    u[0x10 / 4] = tw_tex;
    u[0x14 / 4] = VR_FRAME_H;
    /* the sampler Hmd2 reads the texture with (HLA's): the address word, the LOD range, the filters. It takes no
     * notice of the address mode (0x92 and a clamp-to-border word behaved alike, console 2026-12-01): past an eye's
     * rectangle it reads on into the texture, which is why the eye pairs carry black guard bands */
    u[0x18 / 4] = 0x92;
    u[0x1c / 4] = 0x00fff000;
    u[0x20 / 4] = 0x05500000;
    u[0x28 / 4] = ew; /* each eye's rectangle in the texture (x, y follows its size) */
    u[0x2c / 4] = VR_FRAME_H;
    u[0x30 / 4] = pair ? VR_EYE_GUARD : 0u;
    u[0x38 / 4] = ew;
    u[0x3c / 4] = VR_FRAME_H;
    u[0x40 / 4] = pair ? VR_EYE_GUARD + ew + VR_EYE_GUARD : 0u;
    memcpy(lp + 0x48, tan_l, 16);
    memcpy(lp + 0x58, tan_r, 16);
    /* the render pose (pos @0x68, quat xyzw @0x74). An eye pair's is the head pose it was drawn from (vr_record), so
     * Hmd2 corrects only the head's motion since: a pose held fixed while the head turned made it read far past the
     * eye images (the other eye's picture at the side, the layer from behind; console 2026-12-01). A TV buffer is the
     * window itself: its pose is the window's facing. */
    vr_pose rp;
    memset(&rp, 0, sizeof(rp));
    if (pair)
        rp = s_last.pose;
    else
    {
        vr_pose head;
        if (vr_head_pose(disp, &head))
            vr_window_follow(head.quat, tw);
        vr_window_quat(rp.quat);
    }
    if (rp.quat[0] == 0.0f && rp.quat[1] == 0.0f && rp.quat[2] == 0.0f && rp.quat[3] == 0.0f)
        rp.quat[3] = 1.0f;
    memcpy(lp + 0x68, rp.pos, sizeof(rp.pos));
    memcpy(lp + 0x74, rp.quat, sizeof(rp.quat));
    *(uint64_t *)(lp + 0x88) = disp;
    *(uint64_t *)(lp + 0x90) = frame;
    u[0x98 / 4] = 100;
    u[0xa0 / 4] = ew;
    u[0xa4 / 4] = VR_FRAME_H;
    u[0xa8 / 4] = ew;
    u[0xac / 4] = VR_FRAME_H;
    struct
    {
        void *layers;
        int32_t count, pad;
        void *ext;
    } param = {lp, 1, 0, nullptr};
    const int prc = g_vr.rep_set_param((uint32_t)b, frame, &param, nullptr);
    const int32_t src = sceVideoOutSubmitFlip(g_vr_vh, b, 2, (int64_t)frame);
    g_vr_last_param_rc = prc;
    g_vr_last_submit_rc = src;
    if (prc == 0 && src == 0)
        g_vr_ok++;
    else
        g_vr_submit_fails++;
}

/* a file's text: -1 = no file, else its length (0 = empty) */
static int vr_read_text(const char *path, char *text, size_t size)
{
    const int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    const ssize_t n = read(fd, text, size - 1);
    close(fd);
    text[n > 0 ? n : 0] = 0;
    return n > 0 ? (int)n : 0;
}

/* a number from a file: -1 = no file, else its value (`dflt` when empty or out of [lo, hi]) */
static float vr_read_number(const char *path, float dflt, float lo, float hi)
{
    char text[32];
    const int n = vr_read_text(path, text, sizeof(text));
    if (n < 0)
        return -1.0f;
    const float v = n > 0 ? strtof(text, nullptr) : dflt;
    return v >= lo && v <= hi ? v : dflt;
}

/* the flag: exists = on; its content, a number = the window's half-width tangent, `auto` = the game's field of view
 * (vr_record). The baseline file's, the eye baseline in mm (0 = flat). */
static bool vr_poll_flag(void)
{
    char text[32];
    const int n = vr_read_text(VR_FLAG, text, sizeof(text));
    if (n < 0)
        return false;
    const bool autosize = strncmp(text, "auto", 4) == 0;
    if (autosize != g_vr_tan_auto)
    {
        g_vr_tan_auto = autosize;
        flog(VR_LOG, "window: %s\n", autosize ? "auto (the game's field of view: true size)" : "a fixed size");
    }
    if (!autosize)
    {
        const float v = n > 0 ? strtof(text, nullptr) : VR_TAN_DEFAULT;
        const float tan = v >= 0.1f && v <= 3.0f ? v : VR_TAN_DEFAULT;
        if (tan != g_vr_tan)
        {
            g_vr_tan = tan;
            flog(VR_LOG, "window: half-width tangent %.3f (%.0f degrees wide)\n", (double)tan,
                 (double)(2.0f * atanf(tan) * 57.29578f));
        }
    }
    float ipd = vr_read_number(VR_IPD_FLAG, VR_IPD_DEFAULT, 0.0f, 1000.0f);
    if (ipd < 0.0f)
        ipd = VR_IPD_DEFAULT;
    if (ipd != g_vr_ipd_mm)
    {
        g_vr_ipd_mm = ipd;
        flog(VR_LOG, "stereo: baseline %.1f mm%s\n", (double)ipd, ipd > 0.0f ? "" : " (flat: the TV's frame in both eyes)");
    }
    const float sharp = vr_read_number(VR_SHARP_FLAG, VR_SHARP_DEFAULT, 0.0f, 1.0f);
    const float sh = sharp < 0.0f ? VR_SHARP_DEFAULT : sharp;
    if (sh != g_vr_sharp)
    {
        g_vr_sharp = sh;
        flog(VR_LOG, "stereo: sharpening %.2f\n", (double)sh);
    }
    return true;
}

static void vr_counters(const char *why)
{
    flog(VR_LOG,
         "%s: state %d output %d starts %llu | frames %llu ok %llu (eye pairs %llu) begin fails %llu (last 0x%08x) queue "
         "full %llu no frame %llu submit fails %llu (param 0x%08x flip 0x%08x) | latest %d device restarts %llu | "
         "stereo blocks %llu, ring releases %llu | pose fails %llu (last 0x%08x), window %.1f %.1f deg | %u Hz, vblank "
         "%llu late %llu, queue drops %llu holds %llu trims %llu stale %llu | plans 1/2/3 frames %llu %llu %llu, "
         "resets %llu skips %llu locked %llu, rounds+ %llu | flips vs game frame time %.2f ms, one behind %.2f ms (%llu)\n",
         why, g_vr_state, (int)g_vr_output, (unsigned long long)g_vr_starts, (unsigned long long)g_vr_frames,
         (unsigned long long)g_vr_ok, (unsigned long long)g_vr_stereo_frames, (unsigned long long)g_vr_begin_fails,
         (unsigned)g_vr_last_begin_rc, (unsigned long long)g_vr_queue_full, (unsigned long long)g_vr_no_frame,
         (unsigned long long)g_vr_submit_fails, (unsigned)g_vr_last_param_rc, (unsigned)g_vr_last_submit_rc,
         (int)g_vr_latest, (unsigned long long)g_vr_device_restarts, (unsigned long long)g_vr_stereo_blocks,
         (unsigned long long)g_vr_releases, (unsigned long long)g_vr_pose_fails, (unsigned)g_vr_pose_rc,
         (double)(g_vr_win_yaw * 57.29578f), (double)(g_vr_win_pitch * 57.29578f), (unsigned)g_vr_hz,
         (unsigned long long)g_vr_vblank, (unsigned long long)g_vr_late,
         (unsigned long long)g_vr_q_dropped, (unsigned long long)g_vr_q_holds, (unsigned long long)g_vr_q_trims,
         (unsigned long long)g_vr_q_stale,
         (unsigned long long)g_vr_plan_n[1], (unsigned long long)g_vr_plan_n[2], (unsigned long long)g_vr_plan_n[3],
         (unsigned long long)g_vr_plan_resets, (unsigned long long)g_vr_plan_skips, (unsigned long long)g_vr_plan_locked,
         (unsigned long long)g_fg_extra_rounds,
         g_fg_clock_n ? (double)g_fg_clock_err_us[0] / 1000.0 / (double)g_fg_clock_n : 0.0,
         g_fg_clock_n ? (double)g_fg_clock_err_us[1] / 1000.0 / (double)g_fg_clock_n : 0.0,
         (unsigned long long)g_fg_clock_n);
}

static void *vr_thread(void *arg)
{
    (void)arg;
    uint64_t period_ns = 1000000000ull / 90u;
    uint64_t next_poll = 0, next_log = 0, next_try = 0, frame = 0;
    uint64_t last_begin_us = 0, vblank_us = 0; /* the last frame's begin, the VR port's last vblank (process time) */
    bool want = false;
    for (;;)
    {
        const uint64_t now = tsc();
        if (now >= next_poll)
        {
            want = vr_poll_flag();
            next_poll = now + NS_TO_TSC(500000000ull);
        }
        if (!want || g_vr_state == VR_FAILED)
        {
            vr_output_stop();
            usleep(100000);
            continue;
        }
        if (g_vr_state == VR_IDLE)
        {
            if (now < next_try)
            {
                usleep(100000);
                continue;
            }
            g_vr_state = vr_init();
            next_try = tsc() + NS_TO_TSC(5000000000ull);
            if (g_vr_state != VR_READY)
                continue;
        }
        if (!g_vr_output)
        {
            if (!vr_output_start())
            {
                g_vr_state = VR_FAILED;
                vr_counters("output failed");
                continue;
            }
            last_begin_us = 0;
            vblank_us = 0;
            next_log = tsc() + NS_TO_TSC(2000000000ull);
        }
        /* One frame a refresh, begun VR_BEGIN_PHASE_US after a vblank of the VR port: the grid from its last vblank
         * time, carried on a period at a time when that is stale. Period - 300 us after the last begin, BeginFrame not
         * holding, began 1.35% more frames than the headset showed (console 2026-12-01: 20977 for 20698 made; Hmd2
         * drops the extra, as HLA found, and the queue ran dry). HLA's cure, at most one frame ahead of the port's
         * vblank count, fed back on itself here: the count rose 74 .. 81 a second for 40 s, the queue overflowed (477
         * drops) and stayed full. */
        period_ns = 1000000000ull / g_vr_hz;
        {
            const uint64_t period_us = period_ns / 1000u, now_us = sceKernelGetProcessTime();
            uint64_t vst[32] = {};
            if (sceVideoOutGetVblankStatus(g_vr_vh, vst) == 0 && vst[0] && vst[1])
            {
                g_vr_vblank = vst[0];
                vblank_us = vst[1];
            }
            /* the first grid point half a period or more after the last begin */
            const uint64_t earliest = last_begin_us ? last_begin_us + period_us / 2u : now_us;
            uint64_t due = vblank_us ? vblank_us + VR_BEGIN_PHASE_US : earliest;
            if (due < earliest)
                due += (earliest - due + period_us - 1u) / period_us * period_us;
            if (due > now_us)
                usleep((unsigned)(due - now_us < 3u * period_us ? due - now_us : 3u * period_us));
            else if (now_us - due > 1000u)
                g_vr_late++;
        }
        last_begin_us = sceKernelGetProcessTime();
        vr_frame(++frame);
        if (tsc() >= next_log)
        {
            vr_counters("running");
            next_log = tsc() + NS_TO_TSC(10000000000ull);
        }
    }
    return nullptr;
}

alignas(0x4000) static uint8_t g_vr_stack[256u * 1024u];
static void vr_start(void)
{
    pthread_attr_t attr;
    pthread_t th = {};
    int rc_set = -99, rc_create = -99;
    if (pthread_attr_init(&attr) == 0)
    {
        rc_set = pthread_attr_setstack(&attr, g_vr_stack, sizeof(g_vr_stack));
        if (rc_set == 0)
            rc_create = pthread_create(&th, &attr, vr_thread, nullptr);
        pthread_attr_destroy(&attr);
    }
    flog("/data/gta6-worker.txt", "vr: thread setstack %d create %d (idle until %s)\n", rc_set, rc_create, VR_FLAG);
}
