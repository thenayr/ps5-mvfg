/* vr.inc - the picture in the PSVR2 headset (VR-DESIGN.md steps 1 and 2: a window fixed in the room, in 3D from the
 * game's depth). Included by loop_label_inline.inc with G6_VR=1; idle until /data/gta6-fg-vr exists.
 *
 * The headset path is HLA-PSVR2's (GPL-3.0, ps5xr/runtime/src/psvr2.c) as ported in gta6-dump/vr/vrpresent.c:
 *   load libSceHmd2 (sysmodule 0x12a) + libSceVrTracker2 (0x12b), bind their 13.60 exports by module base + offset
 *   after a rodata anchor check; sceHmd2Initialize -> Open(foreground user) -> tracker QueryMemory/Initialize/
 *   RegisterDevice -> reprojection QuerySizeAlign/Initialize (~129 MiB of direct memory) -> EnableVrMode(120 Hz) ->
 *   VideoOut bus 32 with one type-0x10 layer per buffer -> wait for VR-port vblanks -> per frame BeginFrame ->
 *   SetParam (FOV tangents, render pose, predicted display time) -> SubmitFlip.
 *
 * Step 1, zero copy: VR buffers 0..3 are OUR 4 registered TV buffers (g_our_bufs, 3840x2176 RGBA8 in 64KB_R_X tiles);
 * each layer's two eye descriptors are the same tiled T# (the words ps5vk writes for a tiled colour image), so both
 * eyes sample the frame the TV was just given. Hmd2's reprojection keeps that window fixed in the room: the render
 * pose is identity and the tangents give a 16:9 window, half-width tangent from the flag file (a number, e.g. 0.85;
 * empty = VR_TAN_DEFAULT), re-read live. Console 2026-11-30: frames submit cleanly at 120 Hz but are NOT displayed:
 * EnableVrMode answers 0x80290019 (the AV-settings service refuses the VR display layout, VR-DESIGN.md §6 step 1
 * "Gate B"), so the headset stays in Cinematic Mode.
 * Step 2: VR buffers 4..9 are eye pairs (side by side, linear) that vrstereo.comp writes in the generator's block from
 * each 4K frame and its depth (vr_record); the present thread names which buffer holds the frame it just showed
 * (vr_shown): the pair when the block wrote one, else the TV buffer.
 *
 * Live switches: /data/gta6-fg-vr (file: on; its content = the window's half-width tangent), /data/gta6-fg-vr-ipd
 * (the eye baseline in mm, default 63; 0 = flat), /data/gta6-fg-vr-swaprb (red/blue swapped in the eye descriptors;
 * read when the output starts, so toggle the VR flag to apply). Log: /data/gta6-vr.txt. */

#include <math.h>
#include <stdlib.h>

/* lsfg_test.cpp declares these after the loop is included */
extern "C" int64_t sceKernelGetDirectMemorySize(void);
extern "C" int32_t sceKernelAllocateDirectMemory(int64_t, int64_t, size_t, size_t, int, int64_t *);
extern "C" int32_t sceKernelMapDirectMemory(void **, size_t, int, int, int64_t, size_t);
#define VR_FLAG "/data/gta6-fg-vr"
#define VR_SWAPRB_FLAG "/data/gta6-fg-vr-swaprb"
#define VR_IPD_FLAG "/data/gta6-fg-vr-ipd" /* the eye baseline in mm, live; 0 = flat */
#define VR_IPD_DEFAULT 63.0f
#define VR_DISPARITY_CAP 96.0f /* eye px (~4.6 degrees at 95 wide): nearer than ~0.6 m reads as 0.6 m */
#define VR_LOG "/data/gta6-vr.txt"
#define VR_TAN_DEFAULT 1.1f /* 95 degrees wide: the owner's pick (0.6 looked small; 1.4 looked no bigger) */
#define VR_MODE_120HZ UINT64_C(0x2000f)
#define VR_QUEUE_FULL ((int32_t)0x8a72001a)
#define VR_NO_DEVICE ((int32_t)0x8a720007) /* sceHmd2Open: the device fds are -1 (Hmd2 loaded before the headset) */
#define VO_BUSY ((int32_t)0x80290009)
#define VR_FRAME_W 3840u
#define VR_FRAME_H 2160u
#define VR_EYE_BASE 4 /* VR buffers 0..3: our TV buffers; 4..9: the eye pairs */
#define VR_EYES 6
#define VR_NBUF (VR_EYE_BASE + VR_EYES)
#define VR_EYE_BYTES ((size_t)VR_FRAME_W * VR_FRAME_H * 4u)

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
static int32_t g_vr_vh = -1;
/* the VR buffer to show: 0..3 our TV buffers (one frame in both eyes), VR_EYE_BASE.. the eye pairs (step 2) */
static volatile int32_t g_vr_latest = -1;
static volatile float g_vr_tan = VR_TAN_DEFAULT;
static volatile float g_vr_ipd_mm = VR_IPD_DEFAULT; /* the eye baseline; 0 = flat (both eyes the TV's frame) */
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
 * VR_EYES side-by-side 3840x2160 RGBA8 textures in one host-visible buffer (its mapping is its GPU address): per
 * output set (the block's target), gen 1, gen 2 and the real frame. */
#include "vrstereo_spv.h"
struct vr_stereo_push
{
    uint32_t seq, slot, rw, rh;
    float sx, sy, near_z, k, cap;
    uint32_t flags;
};
static VkPipeline g_vr_st_pipe = VK_NULL_HANDLE;
static VkPipelineLayout g_vr_st_layout = VK_NULL_HANDLE;
static VkDescriptorSetLayout g_vr_st_dsl = VK_NULL_HANDLE;
static VkDescriptorSet g_vr_st_gen[2][2] = {}; /* [generation][output set] */
static VkDescriptorSet g_vr_st_real[3] = {};   /* [frame count % 3] */
static uint8_t *g_vr_eye = nullptr;            /* the buffer's mapping = its GPU address */
static uint64_t g_vr_stereo_blocks = 0;
static inline int32_t vr_eye_index(uint32_t target, uint32_t kind) /* kind: 0, 1 = gen, 2 = real */
{
    return (int32_t)(VR_EYE_BASE + (target & 1u) * 3u + kind);
}

/* the present thread, after VideoOut took a frame for the TV: the VR buffer that holds it (vr_eye_index, or the TV
 * buffer) */
static inline void vr_shown(int32_t b)
{
    __atomic_store_n(&g_vr_latest, b, __ATOMIC_RELEASE);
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
    const VkDescriptorType types[4] = {CS, ST, SB, SB};
    VkDescriptorSetLayoutBinding b[4] = {};
    for (uint32_t i = 0; i < 4; i++)
    {
        b[i].binding = i;
        b[i].descriptorType = types[i];
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    lci.bindingCount = 4;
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
    VkDescriptorPool pool = VK_NULL_HANDLE;
    if (ok)
    {
        VkDescriptorPoolSize ps[3] = {{CS, 7}, {ST, 7}, {SB, 14}};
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
}

/* the worker, in the generator's block after its resolves (has_gens): the eye pairs of its generated frames and of
 * the real frame, into output set `target`'s slots. True when recorded. */
static bool vr_record(VkCommandBuffer cmd, uint64_t seq, uint32_t gens, uint32_t target)
{
    const float ipd = g_vr_ipd_mm;
    if (!g_vr_eye || !g_vr_output || !g_fg_on || ipd <= 0.0f)
        return false;
    vr_stereo_push pc = {};
    pc.seq = (uint32_t)seq;
    pc.rw = g_fg_block_rw;
    pc.rh = g_fg_block_rh;
    pc.sx = (float)FG_OW / (float)pc.rw;
    pc.sy = (float)FG_OH / (float)pc.rh;
    pc.near_z = g_fg_block_near;
    /* an eye's focal length in eye pixels (1920 across the window's 2 x tangent) x the baseline in metres */
    pc.k = (float)(VR_FRAME_W / 4u) / g_vr_tan * (ipd * 0.001f);
    pc.cap = VR_DISPARITY_CAP;
    pc.flags = (g_fg_hdr ? 1u : 0u) | (g_fg_hud_mask ? 2u : 0u);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_vr_st_pipe);
    for (uint32_t kind = 0; kind < 3; kind++)
    {
        if (kind < 2 && kind >= gens)
            continue;
        VkDescriptorSet set = kind < 2 ? g_vr_st_gen[kind][target & 1u] : g_vr_st_real[g_fg_block_count % 3];
        pc.slot = (uint32_t)(vr_eye_index(target, kind) - VR_EYE_BASE);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_vr_st_layout, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cmd, g_vr_st_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        vkCmdDispatch(cmd, VR_FRAME_W / 8u, VR_FRAME_H / 8u, 1);
    }
    g_vr_stereo_blocks++;
    return true;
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
}

static bool vr_output_start(void)
{
    struct stat st;
    const bool swap_rb = stat(VR_SWAPRB_FLAG, &st) == 0;
    const int erc = g_vr.rep_enable(VR_MODE_120HZ);
    const int32_t vh = sceVideoOutOpen(0xff, 32, 0, nullptr);
    if (vh < 0)
    {
        flog(VR_LOG, "output: EnableVrMode 0x%08x, VideoOut bus 32 open 0x%08x\n", (unsigned)erc, (unsigned)vh);
        g_vr.rep_disable();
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
        vr_tsharp((uint32_t *)(g_vr_layer[b] + 0x04), gpu, VR_FRAME_W, VR_FRAME_H, !eye, swap_rb);
        vr_tsharp((uint32_t *)(g_vr_layer[b] + 0x24), gpu, VR_FRAME_W, VR_FRAME_H, !eye, swap_rb);
        g_vr_sets[b].layers = g_vr_layer[b];
        g_vr_sets[b].count = 1;
        g_vr_bufs[b].data = &g_vr_sets[b];
    }
    memset(g_vr_attr, 0, sizeof(g_vr_attr));
    sceVideoOutSetBufferAttribute2(g_vr_attr, UINT64_C(0x8000000000000000), 0, VR_FRAME_W, VR_FRAME_H, 0, 0, 0);
    const int32_t rrc = sceVideoOutRegisterBuffers2(vh, 0, 0, g_vr_bufs, nbuf, g_vr_attr, 0x10, nullptr);
    const int32_t crc = rrc == 0 ? sceVideoOutConfigureOutput(vh, VR_MODE_120HZ, nullptr, nullptr, 0) : -1;
    flog(VR_LOG,
         "output: EnableVrMode 0x%08x, bus 32 handle %d, register %d buffers 0x%08x configure 0x%08x, TV buffers %p %p %p "
         "%p, eye pairs %p%s\n",
         (unsigned)erc, (int)vh, nbuf, (unsigned)rrc, (unsigned)crc, (void *)g_our_bufs[0], (void *)g_our_bufs[1],
         (void *)g_our_bufs[2], (void *)g_our_bufs[3], (void *)g_vr_eye, swap_rb ? ", red/blue swapped" : "");
    if (rrc != 0)
    {
        sceVideoOutClose(vh);
        g_vr.rep_disable();
        return false;
    }
    /* Hmd2's queue wedges when flipped before the VR port counts vblanks (the link retrains): up to ~5 s */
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
    flog(VR_LOG, "output: VR-port vblanks %llu after %llu ms\n", (unsigned long long)seen,
         (unsigned long long)((sceKernelGetProcessTime() - t0) / 1000u));
    g_vr_vh = vh;
    g_vr_output = true;
    g_vr_starts++;
    return true;
}

/* one VR frame: the latest frame, a 16:9 window straight ahead - the TV's buffer in both eyes, or its eye pair */
static void vr_frame(uint64_t frame)
{
    g_vr_frames++;
    /* nothing shown on the TV yet: no frame begun (a begun frame must be submitted) */
    const int32_t b = __atomic_load_n(&g_vr_latest, __ATOMIC_ACQUIRE);
    if (b < 0)
    {
        g_vr_no_frame++;
        return;
    }
    int rb = g_vr.rep_begin(frame);
    for (int t = 0; rb == VR_QUEUE_FULL && t < 60; t++)
    {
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
    const float tan_lrud[4] = {tw, tw, th, th};
    const bool pair = b >= VR_EYE_BASE;
    const uint32_t ew = pair ? VR_FRAME_W / 2u : VR_FRAME_W; /* one eye's rectangle of the texture */
    g_vr_stereo_frames += pair;

    uint8_t lp[0x148];
    memset(lp, 0, sizeof(lp));
    uint32_t *const u = (uint32_t *)lp;
    u[0x00 / 4] = 0x10;
    u[0x08 / 4] = VR_FRAME_W; /* the texture */
    u[0x0c / 4] = VR_FRAME_H;
    u[0x10 / 4] = VR_FRAME_W;
    u[0x14 / 4] = VR_FRAME_H;
    u[0x18 / 4] = 0x92; /* the sampler (HLA's) */
    u[0x1c / 4] = 0x00fff000;
    u[0x20 / 4] = 0x05500000;
    u[0x28 / 4] = ew; /* left eye's rectangle at (0, 0) */
    u[0x2c / 4] = VR_FRAME_H;
    u[0x38 / 4] = ew; /* right eye's at (ew, 0) for a pair, (0, 0) for one frame */
    u[0x3c / 4] = VR_FRAME_H;
    u[0x40 / 4] = pair ? ew : 0u;
    memcpy(lp + 0x48, tan_lrud, 16);
    memcpy(lp + 0x58, tan_lrud, 16);
    const float quat_w = 1.0f; /* render pose: origin, identity (pos @0x68, quat xyzw @0x74) */
    memcpy(lp + 0x74 + 12, &quat_w, 4);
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

/* a number from a file: -1 = no file, else its value (`dflt` when empty or out of [lo, hi]) */
static float vr_read_number(const char *path, float dflt, float lo, float hi)
{
    const int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1.0f;
    char text[32];
    const ssize_t n = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (n <= 0)
        return dflt;
    text[n] = 0;
    const float v = strtof(text, nullptr);
    return v >= lo && v <= hi ? v : dflt;
}

/* the flag: exists = on; its content, if a number, is the window's half-width tangent. The baseline file's, the eye
 * baseline in mm (0 = flat). */
static bool vr_poll_flag(void)
{
    const float tan = vr_read_number(VR_FLAG, VR_TAN_DEFAULT, 0.1f, 3.0f);
    if (tan < 0.0f)
        return false;
    if (tan != g_vr_tan)
    {
        g_vr_tan = tan;
        flog(VR_LOG, "window: half-width tangent %.3f (%.0f degrees wide)\n", (double)tan,
             (double)(2.0f * atanf(tan) * 57.29578f));
    }
    float ipd = vr_read_number(VR_IPD_FLAG, VR_IPD_DEFAULT, 0.0f, 1000.0f);
    if (ipd < 0.0f)
        ipd = VR_IPD_DEFAULT;
    if (ipd != g_vr_ipd_mm)
    {
        g_vr_ipd_mm = ipd;
        flog(VR_LOG, "stereo: baseline %.1f mm%s\n", (double)ipd, ipd > 0.0f ? "" : " (flat: the TV's frame in both eyes)");
    }
    return true;
}

static void vr_counters(const char *why)
{
    flog(VR_LOG,
         "%s: state %d output %d starts %llu | frames %llu ok %llu (eye pairs %llu) begin fails %llu (last 0x%08x) queue "
         "full %llu no frame %llu submit fails %llu (param 0x%08x flip 0x%08x) | latest %d device restarts %llu | "
         "stereo blocks %llu\n",
         why, g_vr_state, (int)g_vr_output, (unsigned long long)g_vr_starts, (unsigned long long)g_vr_frames,
         (unsigned long long)g_vr_ok, (unsigned long long)g_vr_stereo_frames, (unsigned long long)g_vr_begin_fails,
         (unsigned)g_vr_last_begin_rc, (unsigned long long)g_vr_queue_full, (unsigned long long)g_vr_no_frame,
         (unsigned long long)g_vr_submit_fails, (unsigned)g_vr_last_param_rc, (unsigned)g_vr_last_submit_rc,
         (int)g_vr_latest, (unsigned long long)g_vr_device_restarts, (unsigned long long)g_vr_stereo_blocks);
}

static void *vr_thread(void *arg)
{
    (void)arg;
    const uint64_t period_ns = 1000000000ull / 120u;
    uint64_t next_poll = 0, next_log = 0, next_try = 0, frame = 0, last_begin = 0;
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
            last_begin = 0;
            next_log = tsc() + NS_TO_TSC(2000000000ull);
        }
        /* HLA's pacing: start each frame one period after the last, 300 us early; BeginFrame holds the rest */
        if (last_begin)
        {
            const uint64_t due = last_begin + NS_TO_TSC(period_ns - 300000ull);
            const uint64_t t = tsc();
            if (due > t)
            {
                uint64_t nap_us = TSC_NS(t, due) / 1000u;
                if (nap_us > 3 * period_ns / 1000u)
                    nap_us = 3 * period_ns / 1000u;
                usleep((unsigned)nap_us);
            }
        }
        last_begin = tsc();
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
