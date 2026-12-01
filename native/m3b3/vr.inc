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
 * 63; 0 = flat), /data/gta6-fg-vr-cap (the largest disparity in eye px, default 96: lower flattens what is nearer
 * than ~1 m and narrows the smeared background beside it), /data/gta6-fg-vr-sharp (sharpening, 0 .. 1, default
 * 0.6), /data/gta6-fg-vr-head (file: the game camera follows the head, step 3; the facing when it appears is
 * straight ahead), /data/gta6-fg-vr-steady (the stereo depth steadied over frames: this frame's share, default 0.25;
 * 1 = each frame's own), /data/gta6-fg-vr-grab (file: a crop of each eye of the next frames on show, vr_grab_frame).
 * Read when the output starts
 * (toggle the VR flag to apply): /data/gta6-fg-vr-hz (120, else 90 Hz), /data/gta6-fg-vr-fps (the game's frame rate
 * while the headset shows it, default the refresh / 3), /data/gta6-fg-vr-swaprb (red/blue swapped in the eye
 * descriptors). Log: /data/gta6-vr.txt. */

#include <math.h>
#include <stdlib.h>

/* lsfg_test.cpp declares these after the loop is included */
extern "C" int64_t sceKernelGetDirectMemorySize(void);
extern "C" int32_t sceKernelAllocateDirectMemory(int64_t, int64_t, size_t, size_t, int, int64_t *);
extern "C" int32_t sceKernelAvailableDirectMemorySize(int64_t, int64_t, uint64_t, uint64_t *, uint64_t *);
extern "C" int32_t sceKernelMapDirectMemory(void **, size_t, int, int, int64_t, size_t);
#define VR_FLAG "/data/gta6-fg-vr"
#define VR_SWAPRB_FLAG "/data/gta6-fg-vr-swaprb"
#define VR_8BIT_FLAG "/data/gta6-fg-vr-8bit" /* eye layers 8:8:8:8 instead of 2:10:10:10 (Hmd2's panel); read when the output starts */
#define VR_IPD_FLAG "/data/gta6-fg-vr-ipd" /* the eye baseline in mm, live; 0 = flat */
#define VR_IPD_DEFAULT 63.0f
#define VR_SHARP_FLAG "/data/gta6-fg-vr-sharp" /* contrast-adaptive sharpening of the eye pairs, 0 .. 1, live */
#define VR_SHARP_DEFAULT 1.0f
#define VR_WHITE_FLAG "/data/gta6-fg-vr-white" /* HDR output: the nits shown as the headset's white, live */
#define VR_WHITE_DEFAULT 200.0f
#define VR_GAMMA_FLAG "/data/gta6-fg-vr-gamma" /* the eye images' gamma: > 1 lifts dark areas (dusk), 1 .. 2.5, live */
#define VR_GAMMA_DEFAULT 1.0f
/* lens-matched eye images (Hmd2's lookup tables, vr_warp_fill): 0 (rectilinear) .. 1.5. Whether Hmd2 gets the tables
 * is read when the output starts (the VR flag off/on: 0 then leaves them out); the strength is live. Console
 * 2026-12-05 at 1.35x eyes: 1.0 "can't tell", 1.3 "sharper" than rectilinear; past 1.3 the middle passes both the
 * panel's ~22 px/degree and GTA's 4K picture's (~21 at 84 degrees), and 20-50 degrees out loses */
#define VR_WARP_FLAG "/data/gta6-fg-vr-warp"
#define VR_WARP_DEFAULT 1.3f
#define VR_WARP_TAB 16384u /* floats a table (Hmd2 wants at least the eye's width or height) */
#define VR_BILINEAR_FLAG "/data/gta6-fg-vr-bilinear" /* exists: the frame read bilinear (else Catmull-Rom), live */
#define VR_CAP_FLAG "/data/gta6-fg-vr-cap" /* the largest disparity, eye px, live */
/* in scale-1 eye px: nearer than k / cap shows at that one depth. 64 flattened a scooter's handlebars and the arms
 * into one cutout (everything nearer than ~0.7 m at the 74 degree vehicle FOV, console 2026-12-05); 128 gave them
 * depth (flat only nearer than ~0.35 m); with 160 "128 seemed ok too", and more costs strain and wider fill bands */
#define VR_CAP_DEFAULT 128.0f
#define VR_STEADY_FLAG "/data/gta6-fg-vr-steady" /* this frame's share of the steadied stereo depth, live */
#define VR_STEADY_DEFAULT 0.05f /* console 2026-12-05: 0.25 -> 0.1 -> 0.05 each calmed thin lines, motion fine */
#define VR_HOLD_FLAG "/data/gta6-fg-vr-hold" /* frames a thin line's stereo depth is held when the raster misses it, live */
#define VR_HOLD_DEFAULT 3u
#define VR_FILL_BLUR_FLAG "/data/gta6-fg-vr-fill-blur" /* exists: holes beside near objects blur the background (else mirror it), live */
#define VR_GRAB_FLAG "/data/gta6-fg-vr-grab"
#define VR_SETTLE_US UINT64_C(2000000) /* least time from EnableVrMode to the first flip: the link retrains ~1 s */
#define VR_LOG "/data/gta6-vr.txt"
#define VR_TAN_DEFAULT 1.1f /* 95 degrees wide; not yet compared in real VR mode */
#define VR_MODE_90HZ UINT64_C(0x2000c)
#define VR_MODE_120HZ UINT64_C(0x2000f)
#define VR_HZ_FLAG "/data/gta6-fg-vr-hz" /* the headset's refresh: 120, else 90; read when the output starts */
#define VR_FPS_FLAG "/data/gta6-fg-vr-fps" /* the game's frame rate in VR mode (default refresh / 3); read then too */
#define VR_HEAD_FLAG "/data/gta6-fg-vr-head" /* step 3: the game camera follows the head (vr_cam_hook), live */
#define VR_HEAD_LAG_FLAG "/data/gta6-fg-vr-head-lag" /* step 3: submit the pose this many camera calls before the tag's (negative: after), live */
#define VR_HEAD_RAW_FLAG "/data/gta6-fg-vr-head-raw" /* step 3: generated frames interpolate the head's turn too, live */
#define VR_FREEZE_FLAG "/data/gta6-fg-vr-freeze" /* the headset keeps one pair: Hmd2's correction alone moves it, live */
#define VR_HEAD_DIRECT_FLAG "/data/gta6-fg-vr-head-direct" /* step 3: GTA's camera thread asks the tracker itself, live */
#define VR_HEAD_DEAD_FLAG "/data/gta6-fg-vr-head-dead" /* step 3: degrees the head moves before the game camera does, live */
/* off by default: in a first A/B the block GPU wait went 6.1 -> 13.1 ms at 1 degree (Hmd2 catch-ups 0.16 -> 3.8/s,
 * "lots of judder", console 2026-12-05), but the windows moved between scenes and heavy stretches came with it off
 * too: whether a still camera makes GTA's frame dearer needs a fixed-spot A/B (VR-DESIGN.md step 3) */
#define VR_HEAD_DEAD_DEFAULT 0.0f
/* degrees over which the window's edges fade to black (vrstereo.comp flags bits 24-31), 0 .. 25, live. The edges are
 * where GTA's camera looked: its pose, asked VR_RENDER_AHEAD_US ahead, reaches the panel later (GTA's frame, our block,
 * the queue), so they trail the head ("if I wiggle my head I see them moving around a lot", console 2026-12-05; inside
 * them Hmd2 corrects each frame from the pose it was drawn with). Asking 50 ms ahead made the frames worse and felt
 * laggier; a 3 degree fade was liked (6 less) */
#define VR_EDGE_FADE_FLAG "/data/gta6-fg-vr-edge-fade"
#define VR_EDGE_FADE_DEFAULT 3.0f
#define VR_TIMING_FLAG "/data/gta6-fg-vr-timing" /* exists: a `timing:` line a second (vr_timing_log), live */
#define VR_PHASE_FLAG "/data/gta6-fg-vr-phase" /* us after the VR port's vblank each frame begins, live */
#define VR_QUEUE_FULL ((int32_t)0x8a72001a)
#define VR_NO_DEVICE ((int32_t)0x8a720007) /* sceHmd2Open: the device fds are -1 (Hmd2 loaded before the headset) */
#define VO_BUSY ((int32_t)0x80290009)
#define VR_FRAME_W 3840u
#define VR_FRAME_H 2160u
#define VR_EYE_BASE 4 /* VR buffers 0..3: our TV buffers; 4..10: the eye pairs */
#define VR_EYES 7 /* eye-pair slots, one per frame in turn: 7 keep a queued frame's slot (vr_enqueue_block) */
#define VR_NBUF (VR_EYE_BASE + VR_EYES)
#define VR_EYE_SCALE_FLAG "/data/gta6-fg-vr-eye-scale" /* eye image resolution, 1.0 .. 1.5 (bigger = sharper); read once at stereo init */
#define VR_EYE_SCALE_DEFAULT 1.25f /* console 2026-12-05: 1.15 and 1.25 each "sharper", no extra judder over 85 min */

extern "C" int32_t sceSysmoduleLoadModule(uint16_t id);
extern "C" int32_t sceUserServiceGetForegroundUser(int32_t *user);
extern "C" uint64_t sceKernelGetProcessTime(void);
extern "C" int scePthreadSetprio(pthread_t thread, int prio);
extern "C" int scePthreadGetprio(pthread_t thread, int *prio);
extern "C" int scePthreadGetaffinity(pthread_t thread, uint64_t *mask);
extern "C" int sceKernelGetCurrentCpu(void);
static float vr_read_number(const char *path, float dflt, float lo, float hi); /* below */
/* the tracker's two threads and the VR thread (256 the highest .. 767), read at init. 700 (HLA's) left the tracker
 * behind GTA's threads on its cores, and Hmd2's reprojection (256) waits for its pose each refresh */
#define VR_PRIO_FLAG "/data/gta6-fg-vr-prio"
#define VR_PRIO_DEFAULT 256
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
#define VR_GAME_PHASE_FLAG "/data/gta6-fg-vr-game-phase" /* us after a VR vblank the game's frames are due, live */
#define VR_GAME_PHASE_US 7000u /* with VR_REP_LEAD_US: 6000-8000 left Hmd2 the fewest catch-ups, 10000 twice as many */
#define VR_REP_LEAD_US 7000u   /* Hmd2's lead before each scan-out (vr_init, +0x30): its most, HLA's 3000 too short */
/* the VR port's last vblank in tsc and its period (vr_thread, each refresh), and where on that grid the game's frames
 * are due (vr_game_due) */
static volatile uint64_t g_vr_vb_tsc = 0, g_vr_vb_period_tsc = 0;
static volatile uint32_t g_vr_game_phase_us = VR_GAME_PHASE_US;

/* the flip hook's due time for the game's frame after the one flipped at `last` (tsc): the period on, rounded to the
 * nearest point of the VR port's vblank grid moved by g_vr_game_phase_us. On the CPU's clock alone (last + period)
 * the game's frames drifted against the headset's refreshes by about a refresh in 10 s (console 2026-12-02: a queue
 * trim every ~10 s, and late VR flips in bursts every ~9 s at any submit phase, the generator's GPU work meeting
 * Hmd2's reprojection; the judder came and went with them). */
static uint64_t vr_game_due(uint64_t last)
{
    const uint64_t want = last + g_vr_game_period, vb = g_vr_vb_tsc, p = g_vr_vb_period_tsc;
    if (!g_vr_output || !vb || !p)
        return want;
    const uint64_t g0 = vb + NS_TO_TSC((uint64_t)g_vr_game_phase_us * 1000ull);
    const int64_t d = (int64_t)(want - g0), ip = (int64_t)p;
    const int64_t n = d >= 0 ? (d + ip / 2) / ip : -((-d + ip / 2) / ip);
    return g0 + (uint64_t)(n * ip);
}
static int32_t g_vr_vh = -1;
/* the VR buffer to show: 0..3 our TV buffers (one frame in both eyes), VR_EYE_BASE.. the eye pairs (step 2) */
static volatile int32_t g_vr_latest = -1;
static volatile float g_vr_tan = VR_TAN_DEFAULT;
static volatile bool g_vr_tan_auto = false; /* the flag says `auto`: g_vr_tan follows the game's field of view */
static volatile float g_vr_tan_scale = 1.0f; /* `auto <scale>`: the window's size against the game's field of view */
static float g_vr_fov[4] = {1.842f, 0.947f, 1.329f, 1.329f}; /* the headset's tangents: temple, nose, up, down */
static volatile float g_vr_ipd_mm = VR_IPD_DEFAULT; /* the eye baseline; 0 = flat (both eyes the TV's frame) */
static volatile float g_vr_sharp = VR_SHARP_DEFAULT;
static volatile bool g_vr_10bit = true; /* the eye layers' T# FORMAT 50, vrstereo.comp flags bit 2; set at output start */
static volatile float g_vr_white = VR_WHITE_DEFAULT;
static volatile float g_vr_gamma = VR_GAMMA_DEFAULT;
static volatile bool g_vr_fine = true;  /* Catmull-Rom reads of the frame (VR_BILINEAR_FLAG), vrstereo.comp flags bit 4 */
static volatile float g_vr_warp = 0.0f; /* the lens matching the pass draws with and the tables hold, flags bits 16-23 */
static volatile float g_vr_edge_fade = VR_EDGE_FADE_DEFAULT;
static volatile float g_vr_cap = VR_CAP_DEFAULT;
static volatile float g_vr_steady = VR_STEADY_DEFAULT; /* VR_STEADY_FLAG (mvfg.comp PASS 1); 1 = off */
static volatile uint32_t g_vr_hold = VR_HOLD_DEFAULT;  /* VR_HOLD_FLAG (mvfg.comp PASS 1); 0 = off */
static volatile bool g_vr_fill_mirror = true;          /* not VR_FILL_BLUR_FLAG: vrstereo.comp flags bit 3 */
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
    float white;   // HDR output: the nits shown as white (vrstereo.comp hdr_to_sdr)
    uint32_t stab; // bit 0: the block's steadied depth (mvfg.inc g_fg_stab_z) is read
    float tg;                            // the pair's content time (1 = the real frame)
    uint32_t eye_geom; // packed eye geometry: bits 0-9 eye_w/32, 10-19 eye_h/8, 20-29 guard/32 (tex_w = 2*eye_w + 3*guard)
};
static VkPipeline g_vr_st_pipe = VK_NULL_HANDLE;
static VkPipelineLayout g_vr_st_layout = VK_NULL_HANDLE;
static VkDescriptorSetLayout g_vr_st_dsl = VK_NULL_HANDLE;
static VkDescriptorSet g_vr_st_gen[2][2] = {}; /* [generation][output set] */
static VkDescriptorSet g_vr_st_real[3] = {};   /* [frame count % 3] */
static uint8_t *g_vr_eye = nullptr;            /* the buffer's mapping = its GPU address */
static VkBuffer g_vr_land = VK_NULL_HANDLE;    /* phase 0's marks, one uint per window cell of each eye */
static VkImageView g_vr_dmap = VK_NULL_HANDLE; /* phase 0's disparity per depth texel, read by phase 1 */
static float *g_vr_warp_tab = nullptr; /* Hmd2's tables: left across, left down, right across, right down, VR_WARP_TAB
                                        * floats apart; the mapping = the GPU address */
static bool g_vr_warp_on = false;      /* the eye layers were registered with the tables (vr_output_start) */
/* runtime eye geometry, computed once at stereo init from VR_EYE_SCALE_FLAG (vr_compute_eye_geom); the source frame
 * (TV buffers, VideoOut attribute, flat layer) stays VR_FRAME_W x VR_FRAME_H whatever the scale */
static float g_vr_eye_scale = 1.0f;
static uint32_t g_vr_eye_w = 1920u; /* per eye, multiple of 32 */
static uint32_t g_vr_eye_h = 2160u; /* multiple of 8 */
static uint32_t g_vr_guard = 384u;  /* a black band before, between and after the eye images, multiple of 32 */
static uint32_t g_vr_tex_w = 4992u; /* 2*eye_w + 3*guard, a multiple of 64 (vr_tsharp linear rows) */
static size_t g_vr_eye_bytes = 0;   /* one slot: tex_w * eye_h * 4 */
static size_t g_vr_land_bytes = 0;  /* phase 0's marks: 2 * eye_w * eye_h * 4 */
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
/* each eye pair's render pose, by frame number (vr_record_pair): the head pose its picture was drawn from */
static vr_pose g_vr_frame_pose[8];
static vr_pose g_vr_pose_prev, g_vr_pose_cur; /* the last block's and this one's: generated frames lie between */
static uint64_t g_vr_pose_seq = ~0ull;        /* the frame g_vr_pose_cur is (step 3, vr_block_head) */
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

/* step 3: the head pose for GTA's camera function, asked of the tracker by the VR thread once a refresh, after its
 * flip (vr_head_publish), and read lock-free by the hook (vr_head_published). Asked from GTA's thread itself, at
 * moments the headset's refreshes do not set, late VR flips rose from 0 .. 12 to 7 .. 29 a second (console
 * 2026-12-02, 1080p, head tracking off then on). The hook draws with the pose it reads and that is the render pose,
 * so which moment it was predicted for does not matter. */
static vr_pose g_vr_pub_pose;
static uint32_t g_vr_pub_seq = 0;                /* even: stable, odd: being written, 0: none yet */
static volatile bool g_vr_head_direct = false;   /* VR_HEAD_DIRECT_FLAG: the hook asks the tracker (the old way) */
static volatile uint32_t g_vr_cam_pose_us_max = 0; /* the hook's longest pose read since the last timing line */

static void vr_head_publish(void)
{
    vr_pose p;
    if (!vr_head_pose(sceKernelGetProcessTime() + VR_RENDER_AHEAD_US, &p))
        return;
    const uint32_t s = g_vr_pub_seq;
    __atomic_store_n(&g_vr_pub_seq, s + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    g_vr_pub_pose = p;
    __atomic_store_n(&g_vr_pub_seq, s + 2u, __ATOMIC_RELEASE);
}

static bool vr_head_published(vr_pose *out)
{
    for (int i = 0; i < 8; i++)
    {
        const uint32_t s = __atomic_load_n(&g_vr_pub_seq, __ATOMIC_ACQUIRE);
        if (s == 0u)
            return false;
        if (s & 1u)
            continue;
        const vr_pose p = g_vr_pub_pose;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&g_vr_pub_seq, __ATOMIC_RELAXED) == s)
        {
            *out = p;
            return true;
        }
    }
    return false;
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

static void vr_quat_mul(const float a[4], const float b[4], float o[4]) /* o = a b, xyzw */
{
    o[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    o[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    o[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    o[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}

/* the pose a fraction t from a to b (t = 1: b); a pose with no rotation yet (all zero) gives b */
static vr_pose vr_pose_lerp(const vr_pose &a, const vr_pose &b, float t)
{
    const float d = a.quat[0] * b.quat[0] + a.quat[1] * b.quat[1] + a.quat[2] * b.quat[2] + a.quat[3] * b.quat[3];
    const float sa = (1.0f - t) * (d < 0.0f ? -1.0f : 1.0f);
    vr_pose p;
    float len = 0.0f;
    for (int i = 0; i < 4; i++)
    {
        p.quat[i] = sa * a.quat[i] + t * b.quat[i];
        len += p.quat[i] * p.quat[i];
    }
    if (t >= 1.0f || len < 1e-6f)
        return b;
    const float inv = 1.0f / sqrtf(len);
    for (int i = 0; i < 4; i++)
        p.quat[i] *= inv;
    for (int i = 0; i < 3; i++)
        p.pos[i] = (1.0f - t) * a.pos[i] + t * b.pos[i];
    return p;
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
static volatile uint64_t g_vr_gpu_wait_ns = 0, g_vr_gpu_waits = 0; /* the present thread's waits for blocks' GPU work */
/* does Hmd2 miss refreshes because our block, copied into GTA's stream without a suspend point, holds the GPU? In busy
 * seconds BeginFrame sometimes predicts a display 8.2 ms ahead instead of 19.3 - the slot the frame before it had: Hmd2
 * catching up after a refresh it missed - with the VR thread waking on time and BeginFrame not holding (console
 * 2026-12-02). The present thread keeps the last blocks' GPU intervals (GTA's label to our marker, process time; end
 * 0 while running); the VR thread counts, for those catch-ups and for every frame (while the intervals are being
 * recorded), whether a block was on the GPU 0-4, 4-8 and 8-12 ms before the frame began */
static volatile uint64_t g_vr_blk_iv[8][2] = {};
static volatile uint32_t g_vr_blk_iv_n = 0;
static uint64_t g_vr_cu[2][4] = {}; /* [catch-ups, all frames][frames, with a block 0-4, 4-8, 8-12 ms before] */
/* the present thread: each block's own GPU time, GTA's label for the frame it follows to its marker (when the label
 * came during the wait for the marker), summed since the last timing line; and all blocks */
static volatile uint64_t g_vr_blk_ns_sum = 0, g_vr_blk_ns_n = 0, g_vr_blk_ns_max = 0, g_vr_blk_all = 0;
/* Hmd2 takes a frame the moment it is flipped: "taken late" was the VR thread flipping late, 9 .. 18 ms after
 * BeginFrame on the busy strip against 0.1 ms on calm ground (console 2026-12-02). Since the last timing line: the
 * longest from the frame's prediction to its flip, of that SetParam and SubmitFlip, frames over 3 ms */
static uint64_t g_vr_sub_max_ns = 0, g_vr_par_max_ns = 0, g_vr_flp_max_ns = 0, g_vr_sub_slow = 0;
static uint64_t g_vr_late = 0, g_vr_vblank = 0; /* frames begun late for their refresh (vr_thread), the vblank count */
/* is a frame one refresh late (BeginFrame's display 8.2 ms ahead, not 19.3) because the thread woke late from its sleep
 * to the refresh grid (scheduling), or because BeginFrame held it (Hmd2)? Since the last timing line: wake-ups more than
 * 2 ms past their due time and the most; BeginFrame calls that held over 2 ms and the longest */
static uint32_t g_vr_wake_slow = 0, g_vr_begin_slow = 0;
static uint64_t g_vr_wake_max_us = 0, g_vr_begin_max_us = 0;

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

/* the present thread, once a block has run: its frames first .. first + n - 1, in order, behind the cushion */
static void vr_enqueue_block(uint64_t first, uint32_t n)
{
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
        g_vr_queue[t % VR_QUEUE] = vr_qe{first + i, g_vr_frame_pose[(first + i) & 7u]};
        __atomic_store_n(&g_vr_q_tail, t + 1u, __ATOMIC_RELEASE);
    }
}

/* the eye geometry for a given scale (1.0 .. 1.5): per-eye width a multiple of 32, height a multiple of 8, the guard
 * band a multiple of 32, the texture width (2*eye_w + 3*guard) bumped up to a multiple of 64 (vr_tsharp linear rows).
 * At scale 1.0 every value is today's (1920 x 2160, guard 384, tex_w 4992). */
static void vr_compute_eye_geom(float s)
{
    g_vr_eye_scale = s;
    g_vr_eye_w = (uint32_t)(1920.0f * s / 32.0f + 0.5f) * 32u;
    g_vr_eye_h = (uint32_t)(2160.0f * s / 8.0f + 0.5f) * 8u;
    g_vr_guard = (uint32_t)(384.0f * s / 32.0f + 0.5f) * 32u;
    g_vr_tex_w = 2u * g_vr_eye_w + 3u * g_vr_guard;
    if (g_vr_tex_w % 64u) /* 3*guard is a multiple of 32; +32 to the guard flips tex_w's 32-bit so it is 64-aligned */
    {
        g_vr_guard += 32u;
        g_vr_tex_w = 2u * g_vr_eye_w + 3u * g_vr_guard;
    }
    g_vr_eye_bytes = (size_t)g_vr_tex_w * g_vr_eye_h * 4u;
    g_vr_land_bytes = (size_t)2u * g_vr_eye_w * g_vr_eye_h * 4u;
}

/* log the free direct memory: the sum of all free extents and the largest, 2 MiB aligned. sceKernelAvailableDirectMemorySize
 * returns the largest free region in [start, total); walk by advancing the search start past each found block (bounded to
 * 64 extents). This finds the disjoint free blocks from the largest rightward, so the sum is a lower bound. */
static void vr_log_free_dmem(const char *when)
{
    const int64_t total = sceKernelGetDirectMemorySize();
    uint64_t sum = 0, largest = 0, start = 0;
    int n = 0;
    for (; n < 64; n++)
    {
        uint64_t addr = 0, size = 0;
        if (sceKernelAvailableDirectMemorySize((int64_t)start, total, 0x200000, &addr, &size) != 0 || size == 0)
            break;
        sum += size;
        if (size > largest)
            largest = size;
        start = addr + size;
        if ((int64_t)start >= total)
        {
            n++;
            break;
        }
    }
    flog(VR_LOG, "stereo: direct memory %lld MiB in all; %d free extents from the largest, sum %llu MiB, largest %llu MiB (%s)\n",
         (long long)(total >> 20), n, (unsigned long long)(sum >> 20), (unsigned long long)(largest >> 20), when);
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
    const VkDescriptorType types[7] = {CS, ST, SB, SB, SB, ST, ST};
    VkDescriptorSetLayoutBinding b[7] = {};
    for (uint32_t i = 0; i < 7; i++)
    {
        b[i].binding = i;
        b[i].descriptorType = types[i];
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    lci.bindingCount = 7;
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
    /* the eye image resolution, read once at module init (a change applies at GTA's next start): bigger = sharper.
     * Hmd2 takes its 129 MiB (32 + 1 + 96) after this, at output start: leave it room (vr_log_free_dmem below) */
    vr_compute_eye_geom(vr_read_number(VR_EYE_SCALE_FLAG, VR_EYE_SCALE_DEFAULT, 1.0f, 1.5f));
    /* the eye buffer (one dedicated host-visible allocation, its mapping = GPU address, 256-byte aligned) and the
     * landing marks (GPU-only, phase 0 -> phase 1). A failed allocation steps the scale down by 0.05 to 1.0: the
     * largest that fits (1.25's 457 MiB did, 1.4's 573 MiB did not, console 2026-12-05). */
    VkDeviceSize eye_bytes = 0;
    VkBuffer eye = VK_NULL_HANDLE;
    void *mapped = nullptr;
    VmaAllocation eye_alloc = VK_NULL_HANDLE, land_alloc = VK_NULL_HANDLE;
    while (ok)
    {
        eye_bytes = (VkDeviceSize)g_vr_eye_bytes * VR_EYES;
        flog(VR_LOG, "stereo: eye images %ux%u (scale %.2f), slot %llu MiB, %u slots = %llu MiB\n",
             (unsigned)g_vr_eye_w, (unsigned)g_vr_eye_h, (double)g_vr_eye_scale, (unsigned long long)(g_vr_eye_bytes >> 20),
             (unsigned)VR_EYES, (unsigned long long)(eye_bytes >> 20));
        vr_log_free_dmem("before eye buffer");
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = eye_bytes;
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        VmaAllocationCreateInfo aci = {};
        aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        VmaAllocationInfo info = {};
        const bool eye_ok = vmaCreateBuffer(allocator, &bci, &aci, &eye, &eye_alloc, &info) == VK_SUCCESS &&
                            info.pMappedData && ((uintptr_t)info.pMappedData & 0xffu) == 0;
        mapped = eye_ok ? info.pMappedData : nullptr;
        bool land_ok = false;
        if (eye_ok)
        {
            VkBufferCreateInfo lbci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            lbci.size = g_vr_land_bytes;
            lbci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
            VmaAllocationCreateInfo laci = {};
            laci.usage = VMA_MEMORY_USAGE_GPU_ONLY;
            land_ok = vmaCreateBuffer(allocator, &lbci, &laci, &g_vr_land, &land_alloc, nullptr) == VK_SUCCESS;
        }
        if (eye_ok && land_ok)
            break;
        flog(VR_LOG, "stereo: eye/land allocation FAILED at scale %.2f (eye %s, land %s)\n", (double)g_vr_eye_scale,
             eye_ok ? "ok" : "no", land_ok ? "ok" : "no");
        if (eye)
        {
            vmaDestroyBuffer(allocator, eye, eye_alloc);
            eye = VK_NULL_HANDLE;
            eye_alloc = VK_NULL_HANDLE;
            mapped = nullptr;
        }
        if (g_vr_land)
        {
            vmaDestroyBuffer(allocator, g_vr_land, land_alloc);
            g_vr_land = VK_NULL_HANDLE;
            land_alloc = VK_NULL_HANDLE;
        }
        if (g_vr_eye_scale <= 1.0f)
        {
            ok = false;
            break;
        }
        vr_compute_eye_geom(g_vr_eye_scale - 0.05f > 1.0f ? g_vr_eye_scale - 0.05f : 1.0f);
    }
    /* the guard bands, black once (the pass writes only the eye images): before, between and after the eyes of
     * every slot, flushed to memory for the GPU and Hmd2 */
    if (ok)
    {
        for (uint32_t s = 0; s < VR_EYES; s++)
            for (uint32_t y = 0; y < g_vr_eye_h; y++)
                for (uint32_t band = 0; band < 3u; band++)
                {
                    uint32_t *const w = (uint32_t *)((uint8_t *)mapped + (size_t)s * g_vr_eye_bytes) +
                                        (size_t)y * g_vr_tex_w + band * (g_vr_guard + g_vr_eye_w);
                    for (uint32_t x = 0; x < g_vr_guard; x++)
                        w[x] = 0xc0000000u; /* black as 8:8:8:8 and as 2:10:10:10 (VR_8BIT_FLAG) */
                    ps5vk_flush_cpu_cache(w, g_vr_guard * 4u);
                }
        g_vr_dmap = fg_image(device, allocator, FG_RW, FG_RH, VK_FORMAT_R32_SFLOAT);
        ok = g_vr_dmap != VK_NULL_HANDLE;
    }
    /* Hmd2's lookup tables for lens-matched eye images (vr_warp_fill), filled when the output starts */
    if (ok)
    {
        VkBufferCreateInfo tbci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        tbci.size = 4u * VR_WARP_TAB * sizeof(float);
        tbci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        VmaAllocationCreateInfo taci = {};
        taci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        taci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        VkBuffer tab = VK_NULL_HANDLE;
        VmaAllocation tab_alloc = VK_NULL_HANDLE;
        VmaAllocationInfo tinfo = {};
        if (vmaCreateBuffer(allocator, &tbci, &taci, &tab, &tab_alloc, &tinfo) == VK_SUCCESS)
        {
            if (tinfo.pMappedData && ((uintptr_t)tinfo.pMappedData & 0xffu) == 0)
                g_vr_warp_tab = (float *)tinfo.pMappedData;
            else
                vmaDestroyBuffer(allocator, tab, tab_alloc);
        }
        if (!g_vr_warp_tab)
            flog(VR_LOG, "stereo: no memory for the lens-matching tables: rectilinear eye images only\n");
    }
    VkDescriptorPool pool = VK_NULL_HANDLE;
    if (ok)
    {
        VkDescriptorPoolSize ps[3] = {{CS, 7}, {ST, 21}, {SB, 21}};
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
        w.buffer(g_vr_land, g_vr_land_bytes);
        w.image(ST, g_fg_stab_z);
        w.image(ST, g_vr_dmap);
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
    vr_log_free_dmem("after setup"); /* the headroom left for a larger eye scale */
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

/* ---- step 3: the game camera follows the head (VR-DESIGN.md §6) ----
 * native/one puts a jump into GTA's camera-to-viewport function (0xa776f0) at VR_VA_CAM_SITE, where the function's
 * stack copy of the camera frame (rbp - 0xe80: rows right, forward, up, then the position; world Z up, console
 * 2026-12-01) is complete and none of it used yet; its stub calls vr_cam_entry while VR_VA_CAM_SLOT holds it
 * (reg_shared.h). vr_cam_hook turns that copy by the head's rotation since the reference facing, so only what is
 * drawn turns: the camera system's own frame (0xd826970), which aiming and movement read, stays the game's, and
 * nothing builds up from frame to frame. Each turned frame carries a 3-bit tag in its near plane's lowest bits (a
 * change of 1e-7), which reaches the upscaler's inputs bit for bit (+0x40, console 2026-12-01): the block finds the
 * pose its real frame was drawn from by it (vr_cam_lookup) and submits that as the render pose, so Hmd2 corrects
 * only the head's motion since. */
#define VR_CAM_TAGS 8u
struct vr_cam_rec
{
    uint32_t near_bits; /* the tagged near plane; 0 while being written */
    uint32_t seq;       /* the camera call's number (g_vr_cam_seq) */
    vr_pose pose;       /* the head pose the frame was drawn from (the tracker's space) */
};
static vr_cam_rec g_vr_cam_ring[VR_CAM_TAGS];
static uint32_t g_vr_cam_seq = 0;
static volatile bool g_vr_head_on = false;       /* VR_HEAD_FLAG exists and the hook is in (vr_head_arm) */
static volatile bool g_vr_head_recenter = false; /* the next frame's facing becomes straight ahead */
static float g_vr_head_ref_yaw = 0.0f;
static uint64_t g_vr_cam_calls = 0, g_vr_cam_found = 0, g_vr_cam_missing = 0;
static uint64_t g_vr_cam_lag[4] = {}; /* camera calls from the tagged one to the newest at the block's flip: 0 1 2 3+ */
static volatile int32_t g_vr_head_lag = 0; /* VR_HEAD_LAG_FLAG: camera calls before the tag's, negative after */
static uint64_t g_vr_cam_off_miss = 0;      /* blocks whose offset call was not in the ring: the tag's own pose */
static volatile bool g_vr_head_raw = false; /* VR_HEAD_RAW_FLAG */
static volatile float g_vr_head_dead = VR_HEAD_DEAD_DEFAULT * 0.017453293f; /* VR_HEAD_DEAD_FLAG, radians */
static volatile bool g_vr_freeze = false;   /* VR_FREEZE_FLAG: no new pairs (the worker records none) */
static_assert(GAME_BASE + VR_VA_CAM_SITE + VR_CAM_SITE_LEN == 0xe784d3ull, "vr_cam_entry's return address");

/* GTA's thread, in its camera function: frame = its stack copy of the camera frame */
extern "C" __attribute__((used)) void vr_cam_hook(uint8_t *frame)
{
    if (!g_vr_head_on || !vr_active())
        return;
    g_vr_cam_calls++;
    vr_pose head;
    float rel[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    const uint64_t p0 = tsc();
    const bool got = g_vr_head_direct ? vr_head_pose(sceKernelGetProcessTime() + VR_RENDER_AHEAD_US, &head)
                                      : vr_head_published(&head);
    const uint32_t pose_us = (uint32_t)(TSC_NS(p0, tsc()) / 1000u);
    if (pose_us > g_vr_cam_pose_us_max)
        g_vr_cam_pose_us_max = pose_us;
    if (got)
    {
        static float s_hold[4];     /* the orientation the camera holds (the dead zone's centre) */
        static bool s_hold_ok = false;
        const float *q = head.quat;
        if (g_vr_head_recenter)
        { /* the facing (-Z turned by q) about +Y */
            g_vr_head_ref_yaw = atan2f(2.0f * (q[0] * q[2] + q[3] * q[1]), 1.0f - 2.0f * (q[0] * q[0] + q[1] * q[1]));
            g_vr_head_recenter = false;
            s_hold_ok = false;
        }
        /* the dead zone: GTA's TAA upscaler rebuilds 4K detail over frames only while its camera holds still, and a
         * head never does (a tremor of a render pixel or two a frame: "softer as soon as head tracking turns on",
         * console 2026-12-05). So the camera holds an orientation while the head stays within the zone of it, and is
         * dragged along at the zone's edge beyond; the frame records the held one, and Hmd2's correction covers the
         * rest, as it does a fixed window. The angle from the relative turn's vector part: acos of a dot near 1 loses
         * ~0.02 degrees to float rounding at this size */
        const float dz = g_vr_head_dead;
        if (dz > 0.0f && s_hold_ok)
        {
            const float ch[4] = {-s_hold[0], -s_hold[1], -s_hold[2], s_hold[3]};
            float d[4];
            vr_quat_mul(ch, q, d);
            const float sv = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            const float ang = 2.0f * asinf(sv < 1.0f ? sv : 1.0f);
            if (ang > dz)
            {
                vr_pose hp = head;
                memcpy(hp.quat, s_hold, sizeof(s_hold));
                memcpy(s_hold, vr_pose_lerp(hp, head, (ang - dz) / ang).quat, sizeof(s_hold));
            }
            memcpy(head.quat, s_hold, sizeof(s_hold));
        }
        else
            memcpy(s_hold, q, sizeof(s_hold));
        s_hold_ok = dz > 0.0f;
        const float h = 0.5f * g_vr_head_ref_yaw, back[4] = {0.0f, -sinf(h), 0.0f, cosf(h)};
        vr_quat_mul(back, q, rel);
    }
    else
    { /* none: the game's own view, drawn at the reference facing */
        memset(&head, 0, sizeof(head));
        head.quat[1] = sinf(0.5f * g_vr_head_ref_yaw);
        head.quat[3] = cosf(0.5f * g_vr_head_ref_yaw);
    }
    /* the rotation in the camera's axes (x right, y forward, z up) from the tracker's (x right, y up, -z forward):
     * H[j][i] = s(j) s(i) R[p(j)][p(i)], p = 0 2 1, s = + - +; the new axis i = sum over j of H[j][i] axis j */
    float m[9];
    vr_quat_matrix(rel, m);
    static const int P[3] = {0, 2, 1};
    static const float S[3] = {1.0f, -1.0f, 1.0f};
    float *row = (float *)frame; /* 3 rows of x y z w; w stays */
    float a[3][3];
    for (int j = 0; j < 3; j++)
        for (int c = 0; c < 3; c++)
            a[j][c] = row[j * 4 + c];
    for (int i = 0; i < 3; i++)
        for (int c = 0; c < 3; c++)
        {
            float v = 0.0f;
            for (int j = 0; j < 3; j++)
                v += S[j] * S[i] * m[P[j] * 3 + P[i]] * a[j][c];
            row[i * 4 + c] = v;
        }
    /* the tag (rbp - 0xe2c: the near plane) and the pose it stands for */
    const uint32_t cseq = __atomic_add_fetch(&g_vr_cam_seq, 1u, __ATOMIC_RELAXED);
    const uint32_t tag = cseq & (VR_CAM_TAGS - 1u);
    uint32_t nb;
    memcpy(&nb, frame + 0x54, sizeof(nb));
    nb = (nb & ~(VR_CAM_TAGS - 1u)) | tag;
    memcpy(frame + 0x54, &nb, sizeof(nb));
    vr_cam_rec &r = g_vr_cam_ring[tag];
    __atomic_store_n(&r.near_bits, 0u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    r.seq = cseq;
    r.pose = head;
    __atomic_store_n(&r.near_bits, nb, __ATOMIC_RELEASE);
}

/* the pose the frame with this (tagged) near plane was drawn from, or with off != 0 the pose of the camera call that
 * many before its, after it when negative (VR_HEAD_LAG_FLAG; the tag's own when that call is not in the ring); false
 * when no turned frame has the tag or the ring has moved on. *cam_seq: the tagged call's number. */
static bool vr_cam_lookup(uint32_t near_bits, int32_t off, vr_pose *out, uint32_t *cam_seq)
{
    const vr_cam_rec &r = g_vr_cam_ring[near_bits & (VR_CAM_TAGS - 1u)];
    if (__atomic_load_n(&r.near_bits, __ATOMIC_ACQUIRE) != near_bits)
        return false;
    const uint32_t s = r.seq;
    vr_pose p = r.pose;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&r.near_bits, __ATOMIC_ACQUIRE) != near_bits)
        return false;
    *cam_seq = s;
    if (off != 0)
    {
        const uint32_t want = s - (uint32_t)off;
        const vr_cam_rec &b = g_vr_cam_ring[want & (VR_CAM_TAGS - 1u)];
        const uint32_t nb = __atomic_load_n(&b.near_bits, __ATOMIC_ACQUIRE);
        const uint32_t bs = b.seq;
        const vr_pose q = b.pose;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (nb == 0u || bs != want || __atomic_load_n(&b.near_bits, __ATOMIC_ACQUIRE) != nb)
            g_vr_cam_off_miss++;
        else
            p = q;
    }
    *out = p;
    return true;
}

/* step 3, each VR block before the generator records (loop_label_inline): the pose this block's real frame (B, frame
 * seq) was drawn from, by its near plane's tag, after the last block's (A) and A's own A, and the head's turns between
 * them for the generator (g_fg_head): with them it takes the turn out of the motion, so its frames are drawn from B's
 * pose and Hmd2's reprojection turns them, exactly, as it does a held frame. Interpolated like other motion, a head
 * turn left the motion vectors' halos round everything (owner 2026-12-02: "the same artifacts as turning with the
 * stick, more pronounced"), and they were gone with real frames only. */
static void vr_block_head(uint64_t seq, uint32_t near_bits, uint32_t cam_latest)
{
    static uint32_t s_run = 0; /* blocks in a row with head poses, each the frame after the last */
    g_fg_head.on = false;
    if (!g_vr_head_on)
    {
        s_run = 0;
        return;
    }
    vr_pose head;
    uint32_t cs = 0;
    if (vr_cam_lookup(near_bits, g_vr_head_lag, &head, &cs))
    {
        g_vr_cam_found++;
        g_vr_cam_lag[cam_latest - cs < 3u ? cam_latest - cs : 3u]++;
    }
    else
    { /* a frame the hook did not turn, or its record already reused: the last pose */
        g_vr_cam_missing++;
        head = g_vr_pose_cur;
    }
    if (seq != g_vr_pose_seq + 1u)
        s_run = 0;
    const vr_pose a = s_run ? g_vr_pose_cur : head, a2 = s_run >= 2u ? g_vr_pose_prev : a;
    g_vr_pose_prev = a;
    g_vr_pose_cur = head;
    g_vr_pose_seq = seq;
    s_run++;
    if (s_run < 2u || g_vr_head_raw)
        return;
    const float ca[4] = {-a.quat[0], -a.quat[1], -a.quat[2], a.quat[3]};
    const float ca2[4] = {-a2.quat[0], -a2.quat[1], -a2.quat[2], a2.quat[3]};
    vr_quat_mul(ca, head.quat, g_fg_head.q_ab); /* rays seen with B's orientation -> A's */
    vr_quat_mul(ca2, a.quat, g_fg_head.q_prev); /* A's -> A's previous frame's */
    g_fg_head.on = true;
}

/* the stub's target, mid-way through GTA's camera function: keeps every register the call may change (the function
 * holds values in xmm/ymm registers across this point), aligns the stack for the call, runs the replaced
 * instruction and goes on at the site's next one (GAME_BASE + VR_VA_CAM_SITE + 7) */
extern "C" void vr_cam_entry(void);
__asm__(".pushsection .text.vr_cam_entry,\"ax\",@progbits\n"
        ".p2align 4\n"
        ".globl vr_cam_entry\n"
        ".hidden vr_cam_entry\n"
        ".type vr_cam_entry,@function\n"
        "vr_cam_entry:\n"
        "  lea -128(%rsp), %rsp\n"
        "  push %rax\n  push %rcx\n  push %rdx\n  push %rsi\n  push %rdi\n"
        "  push %r8\n  push %r9\n  push %r10\n  push %r11\n"
        "  mov %rsp, %rax\n"
        "  and $-32, %rsp\n"
        "  sub $544, %rsp\n"
        "  mov %rax, 512(%rsp)\n"
        "  vmovdqa %ymm0, 0(%rsp)\n  vmovdqa %ymm1, 32(%rsp)\n  vmovdqa %ymm2, 64(%rsp)\n"
        "  vmovdqa %ymm3, 96(%rsp)\n  vmovdqa %ymm4, 128(%rsp)\n  vmovdqa %ymm5, 160(%rsp)\n"
        "  vmovdqa %ymm6, 192(%rsp)\n  vmovdqa %ymm7, 224(%rsp)\n  vmovdqa %ymm8, 256(%rsp)\n"
        "  vmovdqa %ymm9, 288(%rsp)\n  vmovdqa %ymm10, 320(%rsp)\n  vmovdqa %ymm11, 352(%rsp)\n"
        "  vmovdqa %ymm12, 384(%rsp)\n  vmovdqa %ymm13, 416(%rsp)\n  vmovdqa %ymm14, 448(%rsp)\n"
        "  vmovdqa %ymm15, 480(%rsp)\n"
        "  lea -0xe80(%rbp), %rdi\n"
        "  call vr_cam_hook\n"
        "  vmovdqa 0(%rsp), %ymm0\n  vmovdqa 32(%rsp), %ymm1\n  vmovdqa 64(%rsp), %ymm2\n"
        "  vmovdqa 96(%rsp), %ymm3\n  vmovdqa 128(%rsp), %ymm4\n  vmovdqa 160(%rsp), %ymm5\n"
        "  vmovdqa 192(%rsp), %ymm6\n  vmovdqa 224(%rsp), %ymm7\n  vmovdqa 256(%rsp), %ymm8\n"
        "  vmovdqa 288(%rsp), %ymm9\n  vmovdqa 320(%rsp), %ymm10\n  vmovdqa 352(%rsp), %ymm11\n"
        "  vmovdqa 384(%rsp), %ymm12\n  vmovdqa 416(%rsp), %ymm13\n  vmovdqa 448(%rsp), %ymm14\n"
        "  vmovdqa 480(%rsp), %ymm15\n"
        "  mov 512(%rsp), %rsp\n"
        "  pop %r11\n  pop %r10\n  pop %r9\n  pop %r8\n"
        "  pop %rdi\n  pop %rsi\n  pop %rdx\n  pop %rcx\n  pop %rax\n"
        "  lea 128(%rsp), %rsp\n"
        "  mov 0x258(%rbx), %rax\n"
        "  push $0xe784d3\n"
        "  ret\n"
        ".size vr_cam_entry, .-vr_cam_entry\n"
        ".popsection\n");

/* the VR thread, at each flag poll: the hook's slot holds vr_cam_entry while VR runs, VR_HEAD_FLAG exists and the
 * loader put the jump in (VR_VA_CAM_OK); each switch-on takes the head's facing then as straight ahead */
static void vr_head_arm(bool vr_on)
{
    struct stat st;
    const bool want = vr_on && stat(VR_HEAD_FLAG, &st) == 0;
    const bool hook = *(volatile uint64_t *)(uintptr_t)(GAME_BASE + VR_VA_CAM_OK) == VR_CAM_OK_MAGIC;
    const bool on = want && hook;
    static bool s_told = false;
    if (want && !hook && !s_told)
    {
        s_told = true;
        flog(VR_LOG, "head tracking: asked for, but the loader's camera hook is not in (see gta6-fg-loader.txt)\n");
    }
    if (on == g_vr_head_on)
        return;
    volatile uint64_t *slot = (volatile uint64_t *)(uintptr_t)(GAME_BASE + VR_VA_CAM_SLOT);
    if (on)
    {
        g_vr_head_recenter = true;
        g_vr_head_on = true;
        *slot = (uint64_t)(uintptr_t)&vr_cam_entry;
    }
    else
    {
        g_vr_head_on = false;
        *slot = 0;
    }
    flog(VR_LOG, "head tracking: %s\n", on ? "on (the game camera follows the head; the facing now is straight ahead)" : "off");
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
/* step 3: the pose is vr_block_head's, looked up before the generator recorded */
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
        tw = fminf(3.0f, tanf(0.5f * g_fg_block_vfov) * (16.0f / 9.0f) * g_vr_tan_scale);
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
    /* the head pose the pairs are drawn from (and submitted with). Step 3: the pose GTA drew this block's real frame
     * from (its near plane's tag, vr_cam_hook), and the window is that view. Else: the pose about when they show, the
     * window turning after it. */
    vr_pose head;
    const bool head_cam = g_vr_head_on;
    if (head_cam)
        head = g_vr_pose_cur;
    else
    {
        if (vr_head_pose(sceKernelGetProcessTime() + VR_RENDER_AHEAD_US, &head))
            vr_window_follow(head.quat, tw);
        else
        { /* none: drawn from the window's facing, the reprojection turns it (step 1's way) */
            memset(&head, 0, sizeof(head));
            vr_window_quat(head.quat);
        }
        g_vr_pose_prev = head; /* every pair this one: the window turns in the shader */
        g_vr_pose_cur = head;
    }
    vr_stereo_push pc = {};
    pc.seq = (uint32_t)seq;
    pc.rw = g_fg_block_rw;
    pc.rh = g_fg_block_rh;
    pc.sx = (float)FG_OW / (float)pc.rw;
    pc.sy = (float)FG_OH / (float)pc.rh;
    pc.near_z = g_fg_block_near;
    /* an eye's focal length in eye pixels (eye_w across the window's 2 x tangent) x the baseline in metres; an eye
     * pixel is window / eye_w wide (half a 4K pixel at scale 1) */
    pc.k = ipd > 0.0f ? (float)(g_vr_eye_w / 2u) / tw * (ipd * 0.001f) : 0.0f;
    /* the largest disparity is in eye pixels of the scale-1 eye (1920 wide): the same angle at any eye scale */
    pc.cap = g_vr_cap * (float)g_vr_eye_w / 1920.0f;
    pc.flags = (g_fg_hdr ? 1u : 0u) | (g_fg_hud_mask ? 2u : 0u) | (g_vr_10bit ? 4u : 0u) | (g_vr_fill_mirror ? 8u : 0u) |
               (g_vr_fine ? 16u : 0u) | ((uint32_t)((g_vr_gamma - 1.0f) * 100.0f + 0.5f) << 8) |
               ((uint32_t)(g_vr_warp * 100.0f + 0.5f) << 16) | ((uint32_t)(g_vr_edge_fade * 10.0f + 0.5f) << 24);
    pc.tw = tw;
    pc.fov[0] = g_vr_fov[0];
    pc.fov[1] = g_vr_fov[1];
    pc.fov[2] = g_vr_fov[0]; /* the right eye's temple is on its image's right */
    pc.fov[3] = g_vr_fov[1]; /* and its nose on the left */
    pc.fov[4] = g_vr_fov[2];
    pc.fov[5] = g_vr_fov[3];
    pc.sharp = g_vr_sharp;
    pc.white = g_vr_white;
    pc.stab = g_fg_stab_seq == seq ? 1u : 0u;
    pc.eye_geom = (g_vr_eye_w / 32u) | ((g_vr_eye_h / 8u) << 10) | ((g_vr_guard / 32u) << 20);
    if (head_cam)
    { /* the window is the view drawn: no turn */
        for (int i = 0; i < 9; i++)
            pc.rot[i] = i % 4 == 0 ? 1.0f : 0.0f;
    }
    else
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
    g_vr_stereo_blocks++;
    return true;
}

/* the next frame's eye pair, into its slot (frame % VR_EYES): from generated frame `gen` (its output image and
 * per-time depth: read before the generator's next round overwrites them), or the real frame (gen < 0: its ring
 * image and the dilated snapshot), at content time t (1 = the real frame). Its number; its render pose is the
 * block's at t (g_vr_frame_pose): B's when the generator kept B's head orientation (vr_block_head). */
static uint64_t vr_record_pair(VkCommandBuffer cmd, uint32_t target, int gen, float t)
{
    const uint64_t frame = g_vr_next_frame++;
    g_vr_frame_pose[frame & 7u] = g_fg_head.applied ? g_vr_pose_cur : vr_pose_lerp(g_vr_pose_prev, g_vr_pose_cur, t);
    vr_stereo_push pc = g_vr_block_pc;
    VkDescriptorSet set = gen >= 0 ? g_vr_st_gen[gen][target & 1u] : g_vr_st_real[g_fg_block_count % 3];
    pc.slot = (uint32_t)(frame % VR_EYES);
    pc.tg = gen >= 0 ? t : 1.0f;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_vr_st_pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_vr_st_layout, 0, 1, &set, 0, nullptr);
    /* the marks are this frame's: written (one thread per depth texel), read by the warp, cleared */
    pc.phase = 0;
    vkCmdPushConstants(cmd, g_vr_st_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, (pc.rw + 7u) / 8u, (pc.rh + 7u) / 8u, 1);
    pc.phase = 1;
    vkCmdPushConstants(cmd, g_vr_st_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, (2u * g_vr_eye_w) / 8u, g_vr_eye_h / 8u, 1); /* the eye images; the bands are black already */
    pc.phase = 2;
    vkCmdPushConstants(cmd, g_vr_st_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, (2u * g_vr_eye_w) / 8u, g_vr_eye_h / 8u, 1);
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
        const float pf = vr_read_number(VR_PRIO_FLAG, (float)VR_PRIO_DEFAULT, 256.0f, 767.0f);
        const int32_t prio = pf < 0.0f ? VR_PRIO_DEFAULT : (int32_t)pf;
        flog(VR_LOG, "tracker: its threads at priority %d\n", (int)prio);
        *(int32_t *)(ip + 0x08) = prio;
        *(int32_t *)(ip + 0x0c) = prio;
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
        /* +0x10 its thread's priority, +0x14 its cores (moving it, or the tracker's, to all 13 changed nothing),
         * +0x18/+0x1c its GPU compute pipe/queue. +0x30: us, 2000..7000 (0 = 3000), rounded up to 100, which Hmd2
         * hands VideoOut with the headset's port (13.60: 0x18c7b): how early before each scan-out its correction
         * starts [inference; BeginFrame's horizon grew by the same 4 ms]. At 3000 GTA's GPU work at 1296p made it
         * late: the whole view doubled in head turns, even on a frozen pair; none at 720p or with GTA paused, and
         * only slight at 7000 (console 2026-12-04). */
        uint8_t rp[72];
        memset(rp, 0, sizeof(rp));
        *(void **)(rp + 0x00) = work;
        *(void **)(rp + 0x08) = disp;
        *(uint32_t *)(rp + 0x10) = 256;
        *(int32_t *)(rp + 0x14) = 0x1f00;
        *(uint32_t *)(rp + 0x18) = 1;
        *(uint32_t *)(rp + 0x30) = VR_REP_LEAD_US;
        prc = g_vr.rep_init(rp, nullptr);
    }
    flog(VR_LOG, "reprojection: work %llu display %llu bytes, lead %u us, init 0x%08x\n", (unsigned long long)wb.size,
         (unsigned long long)db.size, VR_REP_LEAD_US, (unsigned)prc);
    return prc == 0 ? VR_READY : VR_FAILED;
}

/* Lens-matched eye images (Ghost-VR's "output warp", its warp.h): Hmd2 undoes a warp with per-eye 1D lookup tables,
 * libSceHmd2's "Fsr1dLut" (the registered layer's fsrEn, +0x44), which Horizon Call of the Mountain fills every frame.
 * For each panel pixel Hmd2 works out the eye's rectilinear position u (0..1 across the eye's field of view; one
 * table across, one down), reads the table there and samples the stored image at that position instead. So the pass
 * may store an eye with its pixels spread evenly over angle instead of over tangent: a rectilinear eye over PS VR2's
 * field spends most of its pixels at the edges, where the panel shows few, and too few straight ahead. Strength s
 * blends the two (0 = rectilinear); at 1 the middle holds 1.52x the detail across, 1.44x down, in the same memory.
 * One axis: lo, hi = the tangents of its two edges, position 0 at lo. vrstereo.comp warp_u is the same formula. */
static double vr_warp_u(double w, double lo, double hi, double s)
{
    const double t0 = atan(lo), t1 = atan(hi);
    return (1.0 - s) * w + s * (tan(-t0 + w * (t0 + t1)) + lo) / (lo + hi);
}
/* du/dw: the rectilinear positions one stored one spans */
static double vr_warp_du(double w, double lo, double hi, double s)
{
    const double t0 = atan(lo), t1 = atan(hi), t = tan(-t0 + w * (t0 + t1));
    return (1.0 - s) + s * (t0 + t1) * (1.0 + t * t) / (lo + hi);
}
/* the table Hmd2 reads: entry i = the stored position of rectilinear position (i + 0.5) / n, u(w) inverted by Newton
 * steps from the entry before (u rises with w for s up to ~2.9) */
static void vr_warp_table(float *out, uint32_t n, double lo, double hi, double s)
{
    double w = 0.5 / n;
    for (uint32_t i = 0; i < n; i++)
    {
        const double u = (i + 0.5) / n;
        for (int k = 0; k < 8; k++)
        {
            const double step = (vr_warp_u(w, lo, hi, s) - u) / vr_warp_du(w, lo, hi, s);
            w = w - step < 0.0 ? 0.0 : w - step > 1.0 ? 1.0 : w - step;
            if (fabs(step) < 1e-9)
                break;
        }
        out[i] = (float)w;
    }
}
/* the detail straight ahead against a rectilinear eye: dw/du at the straight-ahead point's stored position (Ghost-VR's
 * warp_centre_gain takes du/dw at tan = 0, exact at strength 1 only: 1.81x for 1.79x at 1.3) */
static double vr_warp_gain(double lo, double hi, double s)
{
    const double u = lo / (lo + hi);
    double w = u;
    for (int k = 0; k < 20; k++)
    {
        const double step = (vr_warp_u(w, lo, hi, s) - u) / vr_warp_du(w, lo, hi, s);
        w = w - step < 0.0 ? 0.0 : w - step > 1.0 ? 1.0 : w - step;
    }
    return 1.0 / vr_warp_du(w, lo, hi, s);
}
/* all four tables at strength s, the headset's tangents: across, the left eye's temple first and the right eye's
 * nose (vrstereo.comp left_t); down, the top first */
static void vr_warp_fill(float s)
{
    const uint32_t n[2] = {g_vr_eye_w, g_vr_eye_h};
    for (int e = 0; e < 2; e++)
        for (int axis = 0; axis < 2; axis++)
        {
            const double lo = axis ? g_vr_fov[2] : e ? g_vr_fov[1] : g_vr_fov[0];
            const double hi = axis ? g_vr_fov[3] : e ? g_vr_fov[0] : g_vr_fov[1];
            float *const t = g_vr_warp_tab + (size_t)(e * 2 + axis) * VR_WARP_TAB;
            vr_warp_table(t, n[axis], lo, hi, (double)s);
            ps5vk_flush_cpu_cache(t, n[axis] * sizeof(float));
        }
}
/* a table's T#: 1D 32_FLOAT, word for word as Horizon Call of the Mountain's (Ghost-VR psvr2.c tsharp_table) */
static void vr_tsharp_table(uint32_t *o, uint64_t gpu, uint32_t n)
{
    memset(o, 0, 32);
    o[0] = (uint32_t)(gpu >> 8);
    o[1] = (uint32_t)(gpu >> 40) | (22u << 20) | (((n - 1u) & 3u) << 30);
    o[2] = ((n - 1u) >> 2) & 0xfffu;
    o[3] = 4u | (8u << 28);
    o[5] = 0x00700000u;
}

/* the words ps5vk writes for an image (ps5vk_draw.c ps5vk_write_image_descriptor): 2D, one level, FORMAT `fmt` (gfx10:
 * 56 8_8_8_8_UNORM, 50 2_10_10_10_UNORM, driver/ps5vk_image.c); tiled = the colour target's SW_MODE 27 (64KB_R_X),
 * else linear (rows of w texels: w a multiple of 64) */
#define VR_FMT_8 56u
#define VR_FMT_10 50u
static void vr_tsharp(uint32_t *o, uint64_t gpu, uint32_t w, uint32_t h, bool tiled, bool swap_rb, uint32_t fmt)
{
    memset(o, 0, 32);
    o[0] = (uint32_t)(gpu >> 8);
    o[1] = (fmt << 20) | (((w - 1u) & 3u) << 30) | (uint32_t)(gpu >> 40);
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

static bool vr_output_start(void)
{
    struct stat st;
    const bool swap_rb = stat(VR_SWAPRB_FLAG, &st) == 0;
    /* the eye layers' format: Hmd2 takes the T# with the registration below (the per-frame SetParam layer carries
     * none; a live rewrite of it showed the pass's 10-bit words as 8-bit, rainbow, console 2026-12-05), so it is set
     * here, with the pass's packing (vrstereo.comp flags bit 2). 10-bit: smoother gradients, the same colours */
    g_vr_10bit = stat(VR_8BIT_FLAG, &st) != 0;
    flog(VR_LOG, "output: eye layers %s\n", g_vr_10bit ? "10-bit (2:10:10:10)" : "8-bit (VR_8BIT_FLAG)");
    /* lens-matched eye images: Hmd2 takes the tables with the registration too, so whether it has them is decided
     * here; the strength stays live (vr_poll_flag refills the tables) */
    {
        const float wf = vr_read_number(VR_WARP_FLAG, VR_WARP_DEFAULT, 0.0f, 1.5f);
        const float warp = wf < 0.0f ? VR_WARP_DEFAULT : wf;
        g_vr_warp_on = g_vr_warp_tab && g_vr_eye && warp > 0.0f;
        g_vr_warp = g_vr_warp_on ? warp : 0.0f;
        if (g_vr_warp_on)
        {
            vr_warp_fill(g_vr_warp);
            const double ga = vr_warp_gain(g_vr_fov[0], g_vr_fov[1], g_vr_warp);
            const double gd = vr_warp_gain(g_vr_fov[2], g_vr_fov[3], g_vr_warp);
            flog(VR_LOG, "output: lens-matched eye images, strength %.2f: %.2fx the detail across, %.2fx down in the middle\n",
                 (double)g_vr_warp, ga, gd);
        }
        else
            flog(VR_LOG, "output: rectilinear eye images (VR_WARP_FLAG)\n");
    }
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
        const uint64_t gpu = eye ? (uint64_t)(uintptr_t)(g_vr_eye + (size_t)(b - VR_EYE_BASE) * g_vr_eye_bytes)
                                 : g_our_bufs[b];
        *(uint32_t *)g_vr_layer[b] = 0x10;
        const uint32_t tw_tex = eye ? g_vr_tex_w : VR_FRAME_W, th_tex = eye ? g_vr_eye_h : VR_FRAME_H;
        const uint32_t fmt = eye && g_vr_10bit ? VR_FMT_10 : VR_FMT_8;
        vr_tsharp((uint32_t *)(g_vr_layer[b] + 0x04), gpu, tw_tex, th_tex, !eye, swap_rb, fmt);
        vr_tsharp((uint32_t *)(g_vr_layer[b] + 0x24), gpu, tw_tex, th_tex, !eye, swap_rb, fmt);
        if (eye && g_vr_warp_on)
        {
            const uint32_t n[2] = {g_vr_eye_w, g_vr_eye_h};
            for (int e = 0; e < 2; e++)
                for (int axis = 0; axis < 2; axis++)
                    vr_tsharp_table((uint32_t *)(g_vr_layer[b] + 0x48 + e * 0x60 + axis * 0x20),
                                    (uint64_t)(uintptr_t)(g_vr_warp_tab + (size_t)(e * 2 + axis) * VR_WARP_TAB), n[axis]);
            g_vr_layer[b][0x44] = 1; /* fsrEn */
        }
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

/* display timing (VR_TIMING_FLAG): each frame's turn on the VR port (VideoOut's flip status: the number of the frame
 * flipped last, the time it was flipped) against the display time Hmd2 predicted for it, and how far ahead of its
 * begin that prediction lay */
struct vr_timing
{
    uint64_t n, skipped, none_new;
    float sum, sum2, lo, hi, ahead_lo, ahead_hi;
    int32_t pending_hi;
    uint32_t q_lo, q_hi;
};
static vr_timing g_vr_tm = {0, 0, 0, 0.0f, 0.0f, 1e9f, -1e9f, 1e9f, -1e9f, 0, ~0u, 0};
static uint64_t g_vr_tm_disp[256], g_vr_tm_frame[256]; /* by frame & 255: its number, its predicted display time */
static volatile bool g_vr_timing_on = false;
static volatile uint32_t g_vr_phase_us = VR_BEGIN_PHASE_US;

static void vr_timing_sample(void)
{
    static int64_t s_last = -1;
    vr_timing &m = g_vr_tm;
    const uint32_t q = __atomic_load_n(&g_vr_q_tail, __ATOMIC_ACQUIRE) - __atomic_load_n(&g_vr_q_head, __ATOMIC_ACQUIRE);
    m.q_lo = q < m.q_lo ? q : m.q_lo;
    m.q_hi = q > m.q_hi ? q : m.q_hi;
    uint64_t st[16] = {0};
    if (sceVideoOutGetFlipStatus(g_vr_vh, st) != 0)
        return;
    const int64_t arg = (int64_t)st[3];
    const int32_t pending = (int32_t)(st[6] >> 32);
    m.pending_hi = pending > m.pending_hi ? pending : m.pending_hi;
    if (arg == s_last)
    {
        m.none_new++;
        return;
    }
    if (s_last >= 0 && arg > s_last + 1)
        m.skipped += (uint64_t)(arg - s_last - 1);
    s_last = arg;
    if (arg < 0 || g_vr_tm_frame[arg & 255] != (uint64_t)arg)
        return;
    const float e = (float)(int64_t)(st[1] - g_vr_tm_disp[arg & 255]) / 1000.0f;
    m.n++;
    m.sum += e;
    m.sum2 += e * e;
    m.lo = e < m.lo ? e : m.lo;
    m.hi = e > m.hi ? e : m.hi;
}

static void vr_timing_log(void)
{
    vr_timing &m = g_vr_tm;
    const float mean = m.n ? m.sum / (float)m.n : 0.0f;
    const float sd = m.n ? sqrtf(fmaxf(0.0f, m.sum2 / (float)m.n - mean * mean)) : 0.0f;
    /* the game's side, since the last line: refreshes that showed the pair before (no new one in time), refreshes a
     * late block dropped, and the GPU wait for each block (GTA's next frame, then the block's own work) */
    static uint64_t s_holds = 0, s_skips = 0, s_wait_ns = 0, s_waits = 0;
    const uint64_t holds = g_vr_q_holds, skips = g_vr_plan_skips, wait_ns = g_vr_gpu_wait_ns, waits = g_vr_gpu_waits;
    const double wait_ms = waits > s_waits ? (double)(wait_ns - s_wait_ns) / 1e6 / (double)(waits - s_waits) : 0.0;
    flog(VR_LOG, "timing: flipped %llu (skipped %llu, no new flip %llu) | flipped - predicted %.2f +- %.2f ms [%.2f, "
         "%.2f] | predicted - begin [%.1f, %.1f] ms | flips pending <= %d | queue %u..%u, trims %llu | phase %u us | "
         "camera pose %s, longest %u us | holds %llu skips %llu, GPU wait %.1f ms a block\n",
         (unsigned long long)m.n, (unsigned long long)m.skipped, (unsigned long long)m.none_new, (double)mean,
         (double)sd, (double)m.lo, (double)m.hi, (double)m.ahead_lo, (double)m.ahead_hi, (int)m.pending_hi,
         m.q_lo, m.q_hi, (unsigned long long)g_vr_q_trims, (unsigned)g_vr_phase_us,
         g_vr_head_direct ? "asked in GTA's thread" : "published", (unsigned)g_vr_cam_pose_us_max,
         (unsigned long long)(holds - s_holds), (unsigned long long)(skips - s_skips), wait_ms);
    flog(VR_LOG, "hmd2 catch-ups %llu: a block of ours on the GPU 0-4 ms before %llu, 4-8 %llu, 8-12 %llu | all frames "
         "%llu: %llu, %llu, %llu\n", (unsigned long long)g_vr_cu[0][0], (unsigned long long)g_vr_cu[0][1],
         (unsigned long long)g_vr_cu[0][2], (unsigned long long)g_vr_cu[0][3], (unsigned long long)g_vr_cu[1][0],
         (unsigned long long)g_vr_cu[1][1], (unsigned long long)g_vr_cu[1][2], (unsigned long long)g_vr_cu[1][3]);
    memset(g_vr_cu, 0, sizeof(g_vr_cu));
    {
        static uint64_t s_sum = 0, s_n = 0, s_all = 0;
        const uint64_t sum = g_vr_blk_ns_sum, n = g_vr_blk_ns_n, all = g_vr_blk_all;
        flog(VR_LOG, "block: our GPU work after GTA's frame %.2f ms mean, %.2f max (%llu of %llu blocks measured)\n",
             n > s_n ? (double)(sum - s_sum) / 1e6 / (double)(n - s_n) : 0.0, (double)g_vr_blk_ns_max / 1e6,
             (unsigned long long)(n - s_n), (unsigned long long)(all - s_all));
        s_sum = sum;
        s_n = n;
        s_all = all;
        g_vr_blk_ns_max = 0;
    }
    flog(VR_LOG, "vr thread: prediction to flip max %.2f ms (SetParam %.2f, SubmitFlip %.2f), over 3 ms %llu | woke "
         "late > 2 ms %u (max %.2f ms), BeginFrame held > 2 ms %u (max %.2f ms)\n",
         (double)g_vr_sub_max_ns / 1e6, (double)g_vr_par_max_ns / 1e6, (double)g_vr_flp_max_ns / 1e6,
         (unsigned long long)g_vr_sub_slow, g_vr_wake_slow, (double)g_vr_wake_max_us / 1e3,
         g_vr_begin_slow, (double)g_vr_begin_max_us / 1e3);
    g_vr_sub_max_ns = g_vr_par_max_ns = g_vr_flp_max_ns = g_vr_sub_slow = 0;
    g_vr_wake_slow = g_vr_begin_slow = 0;
    g_vr_wake_max_us = g_vr_begin_max_us = 0;
    s_holds = holds;
    s_skips = skips;
    s_wait_ns = wait_ns;
    s_waits = waits;
    g_vr_cam_pose_us_max = 0;
    m = {0, 0, 0, 0.0f, 0.0f, 1e9f, -1e9f, 1e9f, -1e9f, 0, ~0u, 0};
}

/* diagnostics, VR_GRAB_FLAG (file): a crop of each eye of the next VR_GRAB_N frames on show, in their order, copied
 * after each is submitted into g_vr_grab for a debugger to read (its address logged); the flag goes once they are in.
 * vr_grab_hdr, then per frame the left eye's crop and the right's (rows y0 .. + h, each eye's middle w columns, RGBA8).
 * The same frame number twice in a row: no new pair that refresh. rq: each frame's submitted render pose, dq: the head
 * pose the tracker predicts for its display time (disp), so a world-fixed point should sit still after Hmd2 turns each
 * picture by dq against rq (the head's strobe, console 2026-12-02); rp, dp: the same two poses' positions. */
#define VR_GRAB_N 24u
#define VR_GRAB_W 768u
#define VR_GRAB_H 96u
struct vr_grab_hdr
{
    uint64_t magic, n, frames[VR_GRAB_N], tsc[VR_GRAB_N];
    uint32_t w, h, y0, x0[2];
    float rq[VR_GRAB_N][4], dq[VR_GRAB_N][4];
    uint64_t disp[VR_GRAB_N];
    float rp[VR_GRAB_N][3], dp[VR_GRAB_N][3];
};
static_assert(sizeof(vr_grab_hdr) == 1960u, "the reader's layout");
static uint8_t *g_vr_grab = nullptr;
static uint32_t g_vr_grab_n = 0;
static bool g_vr_grab_armed = false;

static void vr_grab_arm(void)
{
    if (!g_vr_grab)
        g_vr_grab = (uint8_t *)malloc(sizeof(vr_grab_hdr) + (size_t)VR_GRAB_N * 2u * VR_GRAB_H * VR_GRAB_W * 4u);
    if (!g_vr_grab)
    {
        unlink(VR_GRAB_FLAG);
        flog(VR_LOG, "grab: no memory\n");
        return;
    }
    vr_grab_hdr *const h = (vr_grab_hdr *)g_vr_grab;
    memset(h, 0, sizeof(*h));
    h->magic = 0x0033424152475256ull; /* "VRGRAB3" */
    h->w = VR_GRAB_W;
    h->h = VR_GRAB_H;
    h->y0 = (g_vr_eye_h - VR_GRAB_H) / 2u;
    h->x0[0] = g_vr_guard + (g_vr_eye_w - VR_GRAB_W) / 2u;
    h->x0[1] = 2u * g_vr_guard + g_vr_eye_w + (g_vr_eye_w - VR_GRAB_W) / 2u;
    g_vr_grab_n = 0;
    g_vr_grab_armed = true;
    flog(VR_LOG, "grab: armed, %u frames into %p\n", VR_GRAB_N, (void *)g_vr_grab);
}

static void vr_grab_frame(bool pair, uint64_t frame, const vr_pose &rp, uint64_t disp)
{
    if (!g_vr_grab_armed || !pair || !g_vr_eye)
        return;
    vr_grab_hdr *const h = (vr_grab_hdr *)g_vr_grab;
    const uint8_t *const slot = g_vr_eye + (size_t)(frame % VR_EYES) * g_vr_eye_bytes;
    uint8_t *dst = g_vr_grab + sizeof(vr_grab_hdr) + (size_t)g_vr_grab_n * 2u * VR_GRAB_H * VR_GRAB_W * 4u;
    for (int e = 0; e < 2; e++)
        for (uint32_t y = 0; y < VR_GRAB_H; y++, dst += VR_GRAB_W * 4u)
            memcpy(dst, slot + ((size_t)(h->y0 + y) * g_vr_tex_w + h->x0[e]) * 4u, VR_GRAB_W * 4u);
    h->frames[g_vr_grab_n] = frame;
    h->tsc[g_vr_grab_n] = tsc();
    memcpy(h->rq[g_vr_grab_n], rp.quat, sizeof(rp.quat));
    memcpy(h->rp[g_vr_grab_n], rp.pos, sizeof(rp.pos));
    vr_pose dp;
    if (vr_head_pose(disp, &dp))
    {
        memcpy(h->dq[g_vr_grab_n], dp.quat, sizeof(dp.quat));
        memcpy(h->dp[g_vr_grab_n], dp.pos, sizeof(dp.pos));
    }
    h->disp[g_vr_grab_n] = disp;
    h->n = ++g_vr_grab_n;
    if (g_vr_grab_n == VR_GRAB_N)
    {
        g_vr_grab_armed = false;
        unlink(VR_GRAB_FLAG);
        flog(VR_LOG, "grab: %u frames at %p\n", VR_GRAB_N, (void *)g_vr_grab);
    }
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
    const uint64_t b0 = sceKernelGetProcessTime();
    int rb = g_vr.rep_begin(frame);
    for (int t = 0; rb == VR_QUEUE_FULL && t < 60; t++)
    {
        if (t == 20)
            vr_ring_release(); /* full for 20 ms: the queue is wedged, not busy */
        g_vr_queue_full++;
        usleep(1000);
        rb = g_vr.rep_begin(frame);
    }
    {
        const uint64_t held = sceKernelGetProcessTime() - b0;
        g_vr_begin_max_us = held > g_vr_begin_max_us ? held : g_vr_begin_max_us;
        g_vr_begin_slow += held > 2000u;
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
    g_vr_tm_disp[frame & 255] = disp;
    g_vr_tm_frame[frame & 255] = frame;
    {
        const float ahead = (float)(int64_t)(disp - sceKernelGetProcessTime()) / 1000.0f;
        g_vr_tm.ahead_lo = ahead < g_vr_tm.ahead_lo ? ahead : g_vr_tm.ahead_lo;
        g_vr_tm.ahead_hi = ahead > g_vr_tm.ahead_hi ? ahead : g_vr_tm.ahead_hi;
    }
    {
        /* a catch-up: BeginFrame gave this frame the display the frame before had (Hmd2 missed a refresh) - not a
         * horizon threshold, which moves with the lead (+0x30) and the phase */
        static uint64_t s_prev_disp = 0;
        const bool cu = s_prev_disp && disp - s_prev_disp < 4000u;
        s_prev_disp = disp;
        const uint32_t n = __atomic_load_n(&g_vr_blk_iv_n, __ATOMIC_ACQUIRE);
        const uint64_t last = n ? g_vr_blk_iv[(n - 1u) & 7u][0] : 0u;
        if (last && b0 > last && b0 - last < 40000u) /* the intervals are being recorded (busy views) */
        {
            bool w[3] = {};
            const uint64_t now = sceKernelGetProcessTime();
            for (uint32_t i = 0; i < 8u && i < n; i++)
            {
                const uint64_t s = g_vr_blk_iv[(n - 1u - i) & 7u][0], e0 = g_vr_blk_iv[(n - 1u - i) & 7u][1];
                const uint64_t e = e0 ? e0 : now;
                for (uint32_t k = 0; k < 3u; k++)
                    w[k] = w[k] || (s < b0 - 4000u * k && e > b0 - 4000u * (k + 1u));
            }
            for (int c = cu ? 0 : 1; c < 2; c++)
            {
                g_vr_cu[c][0]++;
                for (uint32_t k = 0; k < 3u; k++)
                    g_vr_cu[c][k + 1u] += w[k];
            }
        }
    }
    const uint64_t s0 = tsc();
    const float tw = g_vr_tan, th = tw * (9.0f / 16.0f);
    const bool pair = b >= VR_EYE_BASE;
    /* an eye pair covers the headset's whole field of view (the window inside it, black around); a TV buffer is the
     * window itself. Tangents: temple, nose, up, down, the right eye's mirrored */
    const float tan_l[4] = {pair ? g_vr_fov[0] : tw, pair ? g_vr_fov[1] : tw, pair ? g_vr_fov[2] : th, pair ? g_vr_fov[3] : th};
    const float tan_r[4] = {pair ? g_vr_fov[1] : tw, pair ? g_vr_fov[0] : tw, pair ? g_vr_fov[2] : th, pair ? g_vr_fov[3] : th};
    const uint32_t ew = pair ? g_vr_eye_w : VR_FRAME_W; /* one eye's rectangle of the texture */
    const uint32_t eh = pair ? g_vr_eye_h : VR_FRAME_H; /* its height (the source frame's for a TV buffer) */
    g_vr_stereo_frames += pair;

    uint8_t lp[0x148];
    memset(lp, 0, sizeof(lp));
    uint32_t *const u = (uint32_t *)lp;
    u[0x00 / 4] = 0x10;
    const uint32_t tw_tex = pair ? g_vr_tex_w : VR_FRAME_W; /* an eye pair's texture is the wider one */
    u[0x08 / 4] = tw_tex; /* the texture */
    u[0x0c / 4] = eh;
    u[0x10 / 4] = tw_tex;
    u[0x14 / 4] = eh;
    /* the sampler Hmd2 reads the texture with (HLA's): the address word, the LOD range, the filters. It takes no
     * notice of the address mode (0x92 and a clamp-to-border word behaved alike, console 2026-12-01): past an eye's
     * rectangle it reads on into the texture, which is why the eye pairs carry black guard bands */
    u[0x18 / 4] = 0x92;
    u[0x1c / 4] = 0x00fff000;
    u[0x20 / 4] = 0x05500000;
    u[0x28 / 4] = ew; /* each eye's rectangle in the texture (x, y follows its size) */
    u[0x2c / 4] = eh;
    u[0x30 / 4] = pair ? g_vr_guard : 0u;
    u[0x38 / 4] = ew;
    u[0x3c / 4] = eh;
    u[0x40 / 4] = pair ? g_vr_guard + ew + g_vr_guard : 0u;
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
    u[0x98 / 4] = 100u; /* HLA's; Hmd2 refuses the layer at 50 (SetParam 0x8a720009, console 2026-12-04) */
    u[0xa0 / 4] = ew;
    u[0xa4 / 4] = eh;
    u[0xa8 / 4] = ew;
    u[0xac / 4] = eh;
    struct
    {
        void *layers;
        int32_t count, pad;
        void *ext;
    } param = {lp, 1, 0, nullptr};
    const uint64_t s1 = tsc();
    const int prc = g_vr.rep_set_param((uint32_t)b, frame, &param, nullptr);
    const uint64_t s2 = tsc();
    const int32_t src = sceVideoOutSubmitFlip(g_vr_vh, b, 2, (int64_t)frame);
    const uint64_t s3 = tsc();
    {
        const uint64_t all = TSC_NS(s0, s3), par = TSC_NS(s1, s2), flp = TSC_NS(s2, s3);
        g_vr_sub_max_ns = all > g_vr_sub_max_ns ? all : g_vr_sub_max_ns;
        g_vr_par_max_ns = par > g_vr_par_max_ns ? par : g_vr_par_max_ns;
        g_vr_flp_max_ns = flp > g_vr_flp_max_ns ? flp : g_vr_flp_max_ns;
        g_vr_sub_slow += all > 3000000ull;
    }
    g_vr_last_param_rc = prc;
    g_vr_last_submit_rc = src;
    if (prc == 0 && src == 0)
        g_vr_ok++;
    else
        g_vr_submit_fails++;
    vr_timing_sample();
    vr_grab_frame(pair, s_last.frame, rp, disp);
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
    if (autosize)
    {
        const float v = n > 4 ? strtof(text + 4, nullptr) : 1.0f;
        const float sc = v >= 0.5f && v <= 2.0f ? v : 1.0f;
        if (sc != g_vr_tan_scale)
        {
            g_vr_tan_scale = sc;
            flog(VR_LOG, "window: auto, %.3f x the game's field of view\n", (double)sc);
        }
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
    const float cap = vr_read_number(VR_CAP_FLAG, VR_CAP_DEFAULT, 4.0f, 192.0f);
    const float cp = cap < 0.0f ? VR_CAP_DEFAULT : cap;
    if (cp != g_vr_cap)
    {
        g_vr_cap = cp;
        flog(VR_LOG, "stereo: largest disparity %.0f eye px\n", (double)cp);
    }
    const float sharp = vr_read_number(VR_SHARP_FLAG, VR_SHARP_DEFAULT, 0.0f, 1.0f);
    const float sh = sharp < 0.0f ? VR_SHARP_DEFAULT : sharp;
    if (sh != g_vr_sharp)
    {
        g_vr_sharp = sh;
        flog(VR_LOG, "stereo: sharpening %.2f\n", (double)sh);
    }
    const float white = vr_read_number(VR_WHITE_FLAG, VR_WHITE_DEFAULT, 40.0f, 2000.0f);
    const float wh = white < 0.0f ? VR_WHITE_DEFAULT : white;
    if (wh != g_vr_white)
    {
        g_vr_white = wh;
        flog(VR_LOG, "stereo: HDR white at %.0f nits\n", (double)wh);
    }
    const float gm = vr_read_number(VR_GAMMA_FLAG, VR_GAMMA_DEFAULT, 1.0f, 2.5f);
    const float gv = gm < 0.0f ? VR_GAMMA_DEFAULT : gm;
    if (gv != g_vr_gamma)
    {
        g_vr_gamma = gv;
        flog(VR_LOG, "stereo: gamma %.2f\n", (double)gv);
    }
    if (g_vr_warp_on)
    {
        const float wn = vr_read_number(VR_WARP_FLAG, VR_WARP_DEFAULT, 0.0f, 1.5f);
        const float wv = wn < 0.0f ? VR_WARP_DEFAULT : wn;
        if (wv != g_vr_warp)
        {
            vr_warp_fill(wv);
            g_vr_warp = wv;
            flog(VR_LOG, "stereo: lens matching %.2f\n", (double)wv);
        }
    }
    const float fn = vr_read_number(VR_EDGE_FADE_FLAG, VR_EDGE_FADE_DEFAULT, 0.0f, 25.0f);
    const float fv = fn < 0.0f ? VR_EDGE_FADE_DEFAULT : fn;
    if (fv != g_vr_edge_fade)
    {
        g_vr_edge_fade = fv;
        flog(VR_LOG, "stereo: window edges fade over %.1f degrees\n", (double)fv);
    }
    {
        struct stat bst;
        const bool fine = stat(VR_BILINEAR_FLAG, &bst) != 0;
        if (fine != g_vr_fine)
        {
            g_vr_fine = fine;
            flog(VR_LOG, "stereo: frame read %s\n", fine ? "Catmull-Rom" : "bilinear (VR_BILINEAR_FLAG)");
        }
    }
    const float sn = vr_read_number(VR_STEADY_FLAG, VR_STEADY_DEFAULT, 0.02f, 1.0f);
    const float sv = sn < 0.0f ? VR_STEADY_DEFAULT : sn;
    if (sv != g_vr_steady)
    {
        g_vr_steady = sv;
        flog(VR_LOG, "stereo: depth steadied over frames, this frame's share %.2f%s\n", (double)sv,
             sv >= 1.0f ? " (off: each frame's own)" : "");
    }
    const float hn = vr_read_number(VR_HOLD_FLAG, (float)VR_HOLD_DEFAULT, 0.0f, 8.0f);
    const uint32_t hv = hn < 0.0f ? VR_HOLD_DEFAULT : (uint32_t)(hn + 0.5f);
    if (hv != g_vr_hold)
    {
        g_vr_hold = hv;
        flog(VR_LOG, "stereo: a thin line's depth held through %u missed frames%s\n", (unsigned)hv, hv ? "" : " (off)");
    }
    struct stat st;
    const bool mirror = stat(VR_FILL_BLUR_FLAG, &st) != 0;
    if (mirror != g_vr_fill_mirror)
    {
        g_vr_fill_mirror = mirror;
        flog(VR_LOG, "stereo: holes beside near objects %s\n", mirror ? "mirror the background" : "blur the background");
    }
    if (!g_vr_grab_armed && stat(VR_GRAB_FLAG, &st) == 0)
        vr_grab_arm();
    char lt[16];
    const long lv = vr_read_text(VR_HEAD_LAG_FLAG, lt, sizeof(lt)) > 0 ? strtol(lt, nullptr, 10) : 0;
    const int32_t lg = lv < -2 ? -2 : lv > 3 ? 3 : (int32_t)lv;
    if (lg != g_vr_head_lag)
    {
        g_vr_head_lag = lg;
        flog(VR_LOG, "head tracking: submitting the pose %d camera calls %s the tag's\n", lg < 0 ? -lg : lg,
             lg < 0 ? "after" : "before");
    }
    const bool raw = stat(VR_HEAD_RAW_FLAG, &st) == 0;
    if (raw != g_vr_head_raw)
    {
        g_vr_head_raw = raw;
        flog(VR_LOG, "head tracking: generated frames %s\n",
             raw ? "interpolate the head's turn (raw)" : "keep the real frame's head orientation");
    }
    const float dzn = vr_read_number(VR_HEAD_DEAD_FLAG, VR_HEAD_DEAD_DEFAULT, 0.0f, 10.0f);
    const float dzr = (dzn < 0.0f ? VR_HEAD_DEAD_DEFAULT : dzn) * 0.017453293f;
    if (dzr != g_vr_head_dead)
    {
        g_vr_head_dead = dzr;
        flog(VR_LOG, "head tracking: the game camera holds still within %.2f degrees of the head%s\n",
             (double)(dzr / 0.017453293f), dzr > 0.0f ? "" : " (off: it follows every movement)");
    }
    const bool freeze = stat(VR_FREEZE_FLAG, &st) == 0;
    if (freeze != g_vr_freeze)
    {
        g_vr_freeze = freeze;
        flog(VR_LOG, "freeze: %s\n", freeze ? "on (the last pair stays, Hmd2's correction alone moves it)" : "off");
    }
    const bool direct = stat(VR_HEAD_DIRECT_FLAG, &st) == 0;
    if (direct != g_vr_head_direct)
    {
        g_vr_head_direct = direct;
        flog(VR_LOG, "head tracking: the camera's pose %s\n",
             direct ? "asked of the tracker in GTA's thread" : "published by the VR thread");
    }
    g_vr_timing_on = stat(VR_TIMING_FLAG, &st) == 0;
    const float phase = vr_read_number(VR_PHASE_FLAG, (float)VR_BEGIN_PHASE_US, 0.0f, 11000.0f);
    const uint32_t ph = phase < 0.0f ? VR_BEGIN_PHASE_US : (uint32_t)phase;
    if (ph != g_vr_phase_us)
    {
        g_vr_phase_us = ph;
        flog(VR_LOG, "pacing: each frame begins %u us after the VR port's vblank\n", ph);
    }
    const float gphase = vr_read_number(VR_GAME_PHASE_FLAG, (float)VR_GAME_PHASE_US, 0.0f, 11000.0f);
    const uint32_t gph = gphase < 0.0f ? VR_GAME_PHASE_US : (uint32_t)gphase;
    if (gph != g_vr_game_phase_us)
    {
        g_vr_game_phase_us = gph;
        flog(VR_LOG, "pacing: the game's frames due %u us after a VR vblank\n", gph);
    }
    return true;
}

static void vr_counters(const char *why)
{
    flog(VR_LOG,
         "%s: state %d output %d starts %llu | frames %llu ok %llu (eye pairs %llu) begin fails %llu (last 0x%08x) queue "
         "full %llu no frame %llu submit fails %llu (param 0x%08x flip 0x%08x) | latest %d device restarts %llu | "
         "stereo blocks %llu (depth steadied %llu, from scratch %llu), ring releases %llu | pose fails %llu (last "
         "0x%08x), window %.1f %.1f deg | head %d: camera "
         "hooks %llu, poses found %llu missing %llu, camera calls behind at flip 0/1/2/3+ %llu %llu %llu %llu, pose "
         "offset %d (not there %llu) | %u Hz, vblank "
         "%llu late %llu, queue drops %llu holds %llu trims %llu stale %llu | plans 1/2/3 frames %llu %llu %llu, "
         "resets %llu skips %llu locked %llu, rounds+ %llu | flips vs game frame time %.2f ms, one behind %.2f ms (%llu)\n",
         why, g_vr_state, (int)g_vr_output, (unsigned long long)g_vr_starts, (unsigned long long)g_vr_frames,
         (unsigned long long)g_vr_ok, (unsigned long long)g_vr_stereo_frames, (unsigned long long)g_vr_begin_fails,
         (unsigned)g_vr_last_begin_rc, (unsigned long long)g_vr_queue_full, (unsigned long long)g_vr_no_frame,
         (unsigned long long)g_vr_submit_fails, (unsigned)g_vr_last_param_rc, (unsigned)g_vr_last_submit_rc,
         (int)g_vr_latest, (unsigned long long)g_vr_device_restarts, (unsigned long long)g_vr_stereo_blocks,
         (unsigned long long)g_fg_stab_blocks, (unsigned long long)g_fg_stab_fresh,
         (unsigned long long)g_vr_releases, (unsigned long long)g_vr_pose_fails, (unsigned)g_vr_pose_rc,
         (double)(g_vr_win_yaw * 57.29578f), (double)(g_vr_win_pitch * 57.29578f), (int)g_vr_head_on,
         (unsigned long long)g_vr_cam_calls, (unsigned long long)g_vr_cam_found, (unsigned long long)g_vr_cam_missing,
         (unsigned long long)g_vr_cam_lag[0], (unsigned long long)g_vr_cam_lag[1],
         (unsigned long long)g_vr_cam_lag[2], (unsigned long long)g_vr_cam_lag[3], (int)g_vr_head_lag,
         (unsigned long long)g_vr_cam_off_miss,
         (unsigned)g_vr_hz,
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
    {
        int old = -1;
        (void)scePthreadGetprio(pthread_self(), &old);
        const float pf = vr_read_number(VR_PRIO_FLAG, (float)VR_PRIO_DEFAULT, 256.0f, 767.0f);
        const int prio = pf < 0.0f ? VR_PRIO_DEFAULT : (int)pf;
        const int src = scePthreadSetprio(pthread_self(), prio);
        flog(VR_LOG, "thread: priority %d -> %d (0x%08x)\n", old, prio, (unsigned)src);
    }
    {
        uint64_t mask = 0;
        const int grc = scePthreadGetaffinity(pthread_self(), &mask);
        flog(VR_LOG, "thread: cores 0x%llx (0x%08x), now on %d\n", (unsigned long long)mask, (unsigned)grc,
             sceKernelGetCurrentCpu());
    }
    uint64_t period_ns = 1000000000ull / 90u;
    uint64_t next_poll = 0, next_log = 0, next_try = 0, frame = 0, next_timing = 0;
    uint64_t last_begin_us = 0, vblank_us = 0; /* the last frame's begin, the VR port's last vblank (process time) */
    bool want = false;
    for (;;)
    {
        const uint64_t now = tsc();
        if (now >= next_poll)
        {
            want = vr_poll_flag();
            g_fg_vr_wants = want;
            vr_head_arm(want);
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
                const uint64_t t_us = sceKernelGetProcessTime(), t_tsc = tsc();
                g_vr_vb_tsc = t_tsc - NS_TO_TSC((t_us > vst[1] ? t_us - vst[1] : 0ull) * 1000ull);
                g_vr_vb_period_tsc = NS_TO_TSC(period_ns);
            }
            /* the first grid point half a period or more after the last begin */
            const uint64_t earliest = last_begin_us ? last_begin_us + period_us / 2u : now_us;
            uint64_t due = vblank_us ? vblank_us + g_vr_phase_us : earliest;
            if (due < earliest)
                due += (earliest - due + period_us - 1u) / period_us * period_us;
            if (due > now_us)
            {
                usleep((unsigned)(due - now_us < 3u * period_us ? due - now_us : 3u * period_us));
                const uint64_t woke = sceKernelGetProcessTime();
                const uint64_t lag = woke > due ? woke - due : 0u;
                g_vr_wake_max_us = lag > g_vr_wake_max_us ? lag : g_vr_wake_max_us;
                g_vr_wake_slow += lag > 2000u;
            }
            else if (now_us - due > 1000u)
                g_vr_late++;
        }
        last_begin_us = sceKernelGetProcessTime();
        vr_frame(++frame);
        if (g_vr_head_on && !g_vr_head_direct)
            vr_head_publish(); /* the camera hook's pose (step 3), after the flip */
        if (g_vr_timing_on && tsc() >= next_timing)
        {
            vr_timing_log();
            next_timing = tsc() + NS_TO_TSC(1000000000ull);
        }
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
