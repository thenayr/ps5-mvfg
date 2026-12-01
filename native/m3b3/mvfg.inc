/* mvfg.inc - GTA VI MOTION-VECTOR FRAME GENERATION (G6_MVFG=1; 2026-11-28, AI-assisted; MVFG-DESIGN.md phase 3,
 * HANDOFF item 51). Included by loop_label_inline.inc after mvview.inc (it uses mvview's upscaler hook, its
 * descriptor snapshot mv_snapshot and its two dummy views for the game's motion and depth).
 *
 * /data/gta6-fg-mvfg (live) switches the chain from LSFG to this generator; removing it switches back (LSFG's
 * history restarts). Everything else stays: the inline block, the frame ring, the output images the present thread
 * shows, the pacing. Per block j (recorded at frame j's publish, run at frame j+1's flip - item 50's command-buffer
 * ring keeps its tables and push constants alive until then):
 *   pass 0  snapshot the live motion + depth (frame j+1's, items 48/50) into ring slot (j+1) % 3, tagged j+1;
 *   then, if the previous block snapshotted frame j:
 *   pass 1  dilate frame j's motion (nearest depth in 3x3); clear the scatter keys and level 0
 *   pass 2,3 scatter B's texels to t (2x2, nearest depth wins: atomicMax), then their motion
 *   pass 4,5 pyramid down (farthest valid) and up (holes take the parent), per generated frame
 *   pass 7  (HUD rectangles on) is the minimap / compass up? once per block, for both resolves
 *   pass 6  resolve each generated frame at 4K into LSFG's output image (mvfg.comp has the details).
 * The GPU checks the tags itself: a frame whose snapshot never ran is shown as itself, not guessed. */

#include "mvfg_spv.h"

#define FG_RW 2560u
#define FG_RH 1440u
#define FG_OW 3840u
#define FG_OH 2160u
#define FG_LEVELS 6 /* 1280x720 .. 40x23 */
#define FG_PASSES 8

struct fg_push
{
    uint32_t seq, ntimes;
    float t0, t1, t;
    uint32_t half_, hud_mask, stale; /* stale: bit 0 = no new motion (a menu), bit 1 = this frame starts a camera cut */
    uint32_t rw, rh, dw, dh;
    float sx, sy, near_z;
    uint32_t stab; /* PASS 1, VR: FG_STAB_* */
    float q_ab[4], q_prev[4]; /* hud_mask bit 2 (VR step 3): the head's turn B -> A and A -> A's previous frame */
    float tan_[2];            /* the image's half-width and half-height tangents */
};
/* VR's stereo depth (mvfg.comp PASS 1): the game jitters its raster for its TAA, the depth's edges with it; each block
 * steadies B's depth against the last block's (TAA-style, a depth step's texels kept on one side with hysteresis): its
 * history into one of two images, the depth vr.inc's eye pairs read into g_fg_stab_z */
#define FG_STAB_ON 1u   /* write this block's */
#define FG_STAB_HIST 2u /* the last block's is the frame before's, at this size, with no camera cut between */
#define FG_STAB_CUR1 4u /* this block's history is g_fg_stab[1] (the last block's [0]); bits 8..15: this frame's share x 255;
                         * bits 16..23: the frames a thin line's depth is held (g_fg_stab_hold) */
/* VR step 3 (vr.inc vr_block_head, each block before mvfg_record): the head's turn between the block's real frames,
 * which the generator takes out of the motion so its frames keep frame B's head orientation (mvfg.comp head_map).
 * applied: this block's round did (its frames' render pose is B's). */
struct fg_head
{
    bool on, applied;
    float q_ab[4], q_prev[4];
};
static fg_head g_fg_head = {};
/* the fixed HUD rectangles (minimap, compass) shown from the nearer real frame while the shader sees that overlay up;
 * /data/gta6-fg-nohudmask turns it off */
static volatile bool g_fg_hud_mask = true;
/* HDR output: the game's display buffers are 2:10:10:10 words instead of four bytes, and the resolve pass unpacks
 * them itself (mvfg.comp px(); the images stay R8G8B8A8 - the same 32 bits). Found from the game's own buffer
 * (mvfg_detect_hdr); /data/gta6-fg-hdr and /data/gta6-fg-sdr force it either way. LSFG's passes do not know the
 * layout: with HDR output only the motion-vector generator shows a correct picture. */
static volatile bool g_fg_hdr = false;
static int g_fg_hdr_votes = 0;

/* 1 = 10-bit, 0 = 8-bit, -1 = cannot tell. The top byte of a pixel: 8-bit buffers carry alpha there (0xff, or 0x00,
 * or anything if the game left a value in alpha); a 10-bit pixel has its 2-bit alpha in the top two bits (opaque:
 * the byte is >= 0xc0) over six bits of a colour channel, so it varies with the picture. Opaque 10-bit: nearly every
 * sampled byte >= 0xc0 and not nearly all 0xff. Read-only, 4096 pixels spread over the buffer. */
static int mvfg_detect_hdr(void)
{
    const volatile uint8_t *b = (const volatile uint8_t *)(uintptr_t)game_buf(0);
    if (!b)
        return -1;
    const uint32_t npx = 3840u * 2176u, n = 4096u;
    uint32_t ge_c0 = 0, ff = 0;
    for (uint32_t i = 0; i < n; i++)
    {
        const uint32_t px = (uint32_t)(((uint64_t)i * 2654435761ull + 12345ull) % npx);
        const uint8_t top = b[(size_t)px * 4u + 3u];
        ge_c0 += top >= 0xc0u;
        ff += top == 0xffu;
    }
    /* not every pixel: the buffer is 2176 rows for a 2160-row picture, and the 16 spare rows stay zero (the first
     * version asked for all of them and never saw a 10-bit buffer) */
    if (ge_c0 >= n * 19u / 20u && ff < n * 9u / 10u)
        return 1;
    if (ff >= n * 19u / 20u || ge_c0 < n / 2u)
        return 0;
    return -1;
}
/* menus (HANDOFF item 53): the game does not call its upscaler there, so the motion stays the last world frame's.
 * FG_STALE_RUN blocks in a row without a new apply call -> the snapshot is tagged STALE and the generated frames are the
 * nearer real frame. Two, not one: a single block without a call may be timing (the call landing a block late).
 * /data/gta6-fg-nostale turns it off. */
#define FG_STALE_RUN 2u
static volatile bool g_fg_stale_on = true;
static uint64_t g_fg_calls_seen = 0, g_fg_stale_blocks = 0, g_fg_call_hist[4] = {};
static uint32_t g_fg_zero_run = 0;
/* camera cuts (HANDOFF item 55): a real frame for which the game reset its upscaler's history (mvview's g_mv_cuts) is
 * tagged CUT; the frames generated between it and the frame before are the nearer real frame (the motion across a cut
 * is meaningless). /data/gta6-fg-nocut turns it off. */
static volatile bool g_fg_cut_on = true;
static uint64_t g_fg_cuts_seen = 0, g_fg_cut_blocks = 0;

static bool g_fg_ready = false;
static volatile bool g_fg_on = false;
static volatile bool g_fg_vr_wants = false; /* the VR flag is up (vr.inc's thread): the headset needs this generator */
static uint64_t g_fg_last_seq = ~0ull; /* the last block that recorded a snapshot (seq) */
static uint64_t g_fg_blocks = 0, g_fg_gen_blocks = 0, g_fg_switches = 0;
static VkPipeline g_fg_pipe[FG_PASSES] = {};
static VkPipelineLayout g_fg_playout[FG_PASSES] = {};
static VkDescriptorSetLayout g_fg_dsl[FG_PASSES] = {};
static VkDescriptorPool g_fg_pool = VK_NULL_HANDLE;
static VkDescriptorSet g_fg_set_snap, g_fg_set_prep, g_fg_set_scatter, g_fg_set_scatter2;
static VkDescriptorSet g_fg_set_down[2][FG_LEVELS], g_fg_set_up[2][FG_LEVELS];
static VkDescriptorSet g_fg_set_resolve[3][2][2]; /* [frame count % 3][generation][output set] */
static VkImageView g_fg_dil = VK_NULL_HANDLE;
static VkImageView g_fg_stab[2] = {}, g_fg_stab_z = VK_NULL_HANDLE; /* the history (by block, in turn); the eye pairs' depth */
static bool g_fg_stab_on = false;      /* this block: the VR path's eye pairs read it (loop_label_inline) */
static float g_fg_stab_new = 0.25f;    /* this frame's share (the VR path's /data/gta6-fg-vr-steady) */
static uint32_t g_fg_stab_hold = 0;    /* frames a thin line's depth is held (/data/gta6-fg-vr-hold), 0 .. 8 */
static uint64_t g_fg_stab_seq = ~0ull; /* the last block that wrote one; its image and render size */
static uint32_t g_fg_stab_cur = 0, g_fg_stab_rw = 0, g_fg_stab_rh = 0;
static uint64_t g_fg_stab_blocks = 0, g_fg_stab_fresh = 0; /* steadied; of them, with no history */
static VkImageView g_fg_lvl[2][FG_LEVELS + 1] = {};
static uint32_t g_fg_lvl_w[FG_LEVELS + 1], g_fg_lvl_h[FG_LEVELS + 1];
static VkBuffer g_fg_snap = VK_NULL_HANDLE, g_fg_keys = VK_NULL_HANDLE, g_fg_tags = VK_NULL_HANDLE;
static VkSampler g_fg_sampler = VK_NULL_HANDLE;
/* the last recorded block's frame count, render size, near plane and vertical field of view (radians: the upscaler's
 * input +0x48, FSR2's cameraFovAngleVertical; 0 if implausible) for vr.inc's eye pairs, recorded after it */
static uint64_t g_fg_block_count = 0;
static uint32_t g_fg_block_rw = FG_RW, g_fg_block_rh = FG_RH;
static float g_fg_block_near = 0.05f, g_fg_block_vfov = 0.0f;

static VkImageView fg_image(VkDevice device, VmaAllocator allocator, uint32_t w, uint32_t h,
                            VkFormat format = VK_FORMAT_R16G16B16A16_SFLOAT)
{
    VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = format;
    ici.extent = {w, h, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_GPU_ONLY;
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    if (vmaCreateImage(allocator, &ici, &aci, &image, &alloc, nullptr) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = ici.format;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    return vkCreateImageView(device, &vci, nullptr, &view) == VK_SUCCESS ? view : VK_NULL_HANDLE;
}

static VkBuffer fg_buffer(VmaAllocator allocator, VkDeviceSize bytes, bool mapped, void **out_mapped)
{
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = bytes;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VmaAllocationCreateInfo aci = {};
    aci.usage = mapped ? VMA_MEMORY_USAGE_CPU_TO_GPU : VMA_MEMORY_USAGE_GPU_ONLY;
    if (mapped)
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    VmaAllocationInfo info = {};
    if (vmaCreateBuffer(allocator, &bci, &aci, &buffer, &alloc, &info) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    if (out_mapped)
        *out_mapped = info.pMappedData;
    return buffer;
}

/* a pass: its set layout (the given descriptor types at bindings 0..n-1), the shared push-constant range, the pipeline */
static bool fg_pass(VkDevice device, int pass, const VkDescriptorType *types, uint32_t n)
{
    VkDescriptorSetLayoutBinding b[8] = {};
    for (uint32_t i = 0; i < n; i++)
    {
        b[i].binding = i;
        b[i].descriptorType = types[i];
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    lci.bindingCount = n;
    lci.pBindings = b;
    if (vkCreateDescriptorSetLayout(device, &lci, nullptr, &g_fg_dsl[pass]) != VK_SUCCESS)
        return false;
    VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(fg_push)};
    VkPipelineLayoutCreateInfo pci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pci.setLayoutCount = 1;
    pci.pSetLayouts = &g_fg_dsl[pass];
    pci.pushConstantRangeCount = 1;
    pci.pPushConstantRanges = &range;
    if (vkCreatePipelineLayout(device, &pci, nullptr, &g_fg_playout[pass]) != VK_SUCCESS)
        return false;
    VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = g_mvfg_spv_words[pass] * 4;
    smi.pCode = g_mvfg_spv[pass];
    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateShaderModule(device, &smi, nullptr, &module) != VK_SUCCESS)
        return false;
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = module;
    ci.stage.pName = "main";
    ci.layout = g_fg_playout[pass];
    return vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &g_fg_pipe[pass]) == VK_SUCCESS;
}

/* descriptor writing: up to 8 bindings of one set */
struct fg_writer
{
    VkWriteDescriptorSet w[8];
    VkDescriptorImageInfo ii[8];
    VkDescriptorBufferInfo bi[8];
    uint32_t n;
    VkDescriptorSet set;
    void begin(VkDescriptorSet s)
    {
        memset(this, 0, sizeof(*this));
        set = s;
    }
    void image(VkDescriptorType type, VkImageView view, VkSampler sampler = VK_NULL_HANDLE)
    {
        ii[n] = {sampler, view, VK_IMAGE_LAYOUT_GENERAL};
        w[n] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[n].dstSet = set;
        w[n].dstBinding = n;
        w[n].descriptorCount = 1;
        w[n].descriptorType = type;
        w[n].pImageInfo = &ii[n];
        n++;
    }
    void buffer(VkBuffer b, VkDeviceSize bytes)
    {
        bi[n] = {b, 0, bytes};
        w[n] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[n].dstSet = set;
        w[n].dstBinding = n;
        w[n].descriptorCount = 1;
        w[n].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w[n].pBufferInfo = &bi[n];
        n++;
    }
    void commit(VkDevice device) { vkUpdateDescriptorSets(device, n, w, 0, nullptr); }
};

static void mvfg_init(VkDevice device, VmaAllocator allocator)
{
    const char *const L = "/data/gta6-worker.txt";
    if (!g_mv_ready || !g_backend)
    {
        flog(L, "mvfg: needs mvview's hook (ready %d) and the backend\n", (int)g_mv_ready);
        return;
    }
    const VkDescriptorType SI = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, SB = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                           ST = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, CS = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    const VkDescriptorType t0[] = {SI, SI, SB, SB}, t1[] = {SB, ST, SB, ST, ST, ST, ST, ST}, t2[] = {ST, SB}, t3[] = {ST, SB, ST, ST},
                           t4[] = {ST, ST}, t6[] = {CS, CS, ST, SB, SB, SB, ST};
    const uint64_t c0 = tsc();
    const bool ok = fg_pass(device, 0, t0, 4) && fg_pass(device, 1, t1, 8) && fg_pass(device, 2, t2, 2) &&
                    fg_pass(device, 3, t3, 4) && fg_pass(device, 4, t4, 2) && fg_pass(device, 5, t4, 2) &&
                    fg_pass(device, 6, t6, 7) && fg_pass(device, 7, t6, 7);
    flog(L, "mvfg: 8 pipelines -> %s (%llu ms)\n", ok ? "ok" : "FAILED", (unsigned long long)(TSC_NS(c0, tsc()) / 1000000ull));
    if (!ok)
        return;

    /* resources (~230 MB from the pool) */
    const size_t rn = (size_t)FG_RW * FG_RH;
    void *tags_mapped = nullptr;
    g_fg_snap = fg_buffer(allocator, rn * 8u * 3u, false, nullptr);
    g_fg_keys = fg_buffer(allocator, rn * 4u * 2u, false, nullptr);
    g_fg_tags = fg_buffer(allocator, 64, true, &tags_mapped);
    g_fg_dil = fg_image(device, allocator, FG_RW, FG_RH);
    for (int h = 0; h < 2; h++) /* .x the smoothed depth (signed: the side), .y the held nearer depth (mvfg.comp PASS 1) */
        g_fg_stab[h] = fg_image(device, allocator, FG_RW, FG_RH, VK_FORMAT_R32G32_SFLOAT);
    g_fg_stab_z = fg_image(device, allocator, FG_RW, FG_RH, VK_FORMAT_R32_SFLOAT);
    bool res = g_fg_snap && g_fg_keys && g_fg_tags && tags_mapped && g_fg_dil && g_fg_stab[0] && g_fg_stab[1] && g_fg_stab_z;
    for (int l = 0; l <= FG_LEVELS; l++)
    {
        g_fg_lvl_w[l] = l == 0 ? FG_RW : (g_fg_lvl_w[l - 1] + 1) / 2;
        g_fg_lvl_h[l] = l == 0 ? FG_RH : (g_fg_lvl_h[l - 1] + 1) / 2;
        for (int h = 0; h < 2; h++)
        {
            g_fg_lvl[h][l] = fg_image(device, allocator, g_fg_lvl_w[l], g_fg_lvl_h[l]);
            res = res && g_fg_lvl[h][l];
        }
    }
    if (tags_mapped)
    {
        memset(tags_mapped, 0xff, 64); /* no frame has a snapshot yet */
        ps5vk_flush_cpu_cache(tags_mapped, 64);
    }
    VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0.0f;
    res = res && vkCreateSampler(device, &sci, nullptr, &g_fg_sampler) == VK_SUCCESS;
    flog(L, "mvfg: buffers + images (~%zu MB) + sampler -> %s\n",
         (rn * 8u * 3u + rn * 8u + rn * 8u * 3u + rn * 8u + rn * 4u * 3u) >> 20, res ? "ok" : "FAILED");
    if (!res)
        return;

    /* descriptor sets */
    {
        VkDescriptorPoolSize ps[4] = {{SI, 4}, {SB, 64}, {ST, 128}, {CS, 32}};
        VkDescriptorPoolCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = 64;
        ci.poolSizeCount = 4;
        ci.pPoolSizes = ps;
        if (vkCreateDescriptorPool(device, &ci, nullptr, &g_fg_pool) != VK_SUCCESS)
        {
            flog(L, "mvfg: descriptor pool FAILED\n");
            return;
        }
    }
    auto alloc_set = [&](int pass) {
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = g_fg_pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &g_fg_dsl[pass];
        VkDescriptorSet s = VK_NULL_HANDLE;
        return vkAllocateDescriptorSets(device, &ai, &s) == VK_SUCCESS ? s : VK_NULL_HANDLE;
    };
    const VkDeviceSize snap_bytes = rn * 8u * 3u, keys_bytes = rn * 4u * 2u;
    fg_writer w;
    bool sets = true;
    g_fg_set_snap = alloc_set(0);
    w.begin(g_fg_set_snap);
    w.image(SI, g_mv_views[0]); /* the game's motion (raw words installed per block) */
    w.image(SI, g_mv_views[1]); /* the game's depth */
    w.buffer(g_fg_snap, snap_bytes);
    w.buffer(g_fg_tags, 64);
    w.commit(device);
    g_fg_set_prep = alloc_set(1);
    w.begin(g_fg_set_prep);
    w.buffer(g_fg_snap, snap_bytes);
    w.image(ST, g_fg_dil);
    w.buffer(g_fg_keys, keys_bytes);
    w.image(ST, g_fg_lvl[0][0]);
    w.image(ST, g_fg_lvl[1][0]);
    w.image(ST, g_fg_stab[0]);
    w.image(ST, g_fg_stab[1]);
    w.image(ST, g_fg_stab_z);
    w.commit(device);
    g_fg_set_scatter = alloc_set(2);
    w.begin(g_fg_set_scatter);
    w.image(ST, g_fg_dil);
    w.buffer(g_fg_keys, keys_bytes);
    w.commit(device);
    g_fg_set_scatter2 = alloc_set(3);
    w.begin(g_fg_set_scatter2);
    w.image(ST, g_fg_dil);
    w.buffer(g_fg_keys, keys_bytes);
    w.image(ST, g_fg_lvl[0][0]);
    w.image(ST, g_fg_lvl[1][0]);
    w.commit(device);
    sets = g_fg_set_snap && g_fg_set_prep && g_fg_set_scatter && g_fg_set_scatter2;
    for (int h = 0; h < 2; h++)
        for (int l = 0; l < FG_LEVELS; l++)
        {
            g_fg_set_down[h][l] = alloc_set(4);
            w.begin(g_fg_set_down[h][l]);
            w.image(ST, g_fg_lvl[h][l]);
            w.image(ST, g_fg_lvl[h][l + 1]);
            w.commit(device);
            g_fg_set_up[h][l] = alloc_set(5);
            w.begin(g_fg_set_up[h][l]);
            w.image(ST, g_fg_lvl[h][l]);
            w.image(ST, g_fg_lvl[h][l + 1]);
            w.commit(device);
            sets = sets && g_fg_set_down[h][l] && g_fg_set_up[h][l];
        }
    for (int r = 0; r < 3; r++)
        for (int g = 0; g < 2; g++)
            for (int target = 0; target < 2; target++)
            {
                const VkImageView a = g_backend->FrameView((uint64_t)((r + 2) % 3)); /* frame count - 1 */
                const VkImageView b = g_backend->FrameView((uint64_t)r);             /* frame count */
                const VkImageView out = g_backend->OutputView((uint32_t)g, (uint32_t)target);
                if (!a || !b || !out)
                {
                    sets = false;
                    continue;
                }
                g_fg_set_resolve[r][g][target] = alloc_set(6);
                w.begin(g_fg_set_resolve[r][g][target]);
                w.image(CS, a, g_fg_sampler);
                w.image(CS, b, g_fg_sampler);
                w.image(ST, g_fg_lvl[g][0]);
                w.buffer(g_fg_keys, keys_bytes);
                w.buffer(g_fg_snap, snap_bytes);
                w.buffer(g_fg_tags, 64);
                w.image(ST, out);
                w.commit(device);
                sets = sets && g_fg_set_resolve[r][g][target];
            }
    g_fg_ready = sets;
    flog(L, "mvfg: descriptor sets -> %s; %s (mkdir /data/gta6-fg-mvfg to switch from LSFG)\n", sets ? "ok" : "FAILED",
         sets ? "READY" : "not available");
}

/* with the live switches (the worker thread) */
static void mvfg_poll(void)
{
    struct stat st;
    const bool mask = stat("/data/gta6-fg-nohudmask", &st) != 0;
    if (mask != g_fg_hud_mask)
    {
        g_fg_hud_mask = mask;
        flog("/data/gta6-worker.txt", "live: mvfg HUD rectangles (minimap, compass) %s\n",
             mask ? "shown from the nearer real frame while up" : "interpolated like the rest");
    }
    {
        bool hdr = g_fg_hdr;
        const char *how = "found from the game's buffer";
        if (stat("/data/gta6-fg-hdr", &st) == 0)
            hdr = true, how = "forced by /data/gta6-fg-hdr";
        else if (stat("/data/gta6-fg-sdr", &st) == 0)
            hdr = false, how = "forced by /data/gta6-fg-sdr";
        else
        {
            /* three polls in a row must agree before it changes (a black or a white screen says nothing) */
            const int d = mvfg_detect_hdr();
            if (d < 0 || (d == 1) == g_fg_hdr)
                g_fg_hdr_votes = 0;
            else if (++g_fg_hdr_votes >= 3)
                hdr = d == 1, g_fg_hdr_votes = 0;
        }
        if (hdr != g_fg_hdr)
        {
            g_fg_hdr = hdr;
            flog("/data/gta6-worker.txt", "live: mvfg display buffers are %s (%s)\n",
                 hdr ? "10-bit (HDR output): unpacked in the resolve pass" : "8-bit (SDR output)", how);
        }
    }
    const bool stale_on = stat("/data/gta6-fg-nostale", &st) != 0;
    if (stale_on != g_fg_stale_on)
    {
        g_fg_stale_on = stale_on;
        flog("/data/gta6-worker.txt", "live: mvfg without new motion (menus) %s\n",
             stale_on ? "shows the nearer real frame" : "warps with the old motion");
    }
    const bool cut_on = stat("/data/gta6-fg-nocut", &st) != 0;
    if (cut_on != g_fg_cut_on)
    {
        g_fg_cut_on = cut_on;
        flog("/data/gta6-worker.txt", "live: mvfg camera cuts %s\n",
             cut_on ? "show the nearer real frame" : "are interpolated like the rest");
    }
    /* with 10-bit buffers LSFG's picture is garbage, and the headset needs this generator's depth (LSFG's flat frames
     * went to it as the TV buffers: the world repeated past the window, console 2026-12-02, SDR): either selects it */
    const bool want = g_fg_ready && (stat("/data/gta6-fg-mvfg", &st) == 0 || g_fg_hdr || g_fg_vr_wants);
    if (want == g_fg_on)
        return;
    g_fg_on = want;
    g_fg_switches++;
    g_fg_last_seq = ~0ull;
    if (!want && g_backend)
        g_backend->Reset(); /* LSFG's history is stale after frames it did not see */
    flog("/data/gta6-worker.txt", "live: %s\n",
         want ? "MOTION-VECTOR frame generation (mvfg)" : "LSFG frame generation (mvfg off; LSFG restarts its history)");
}

static void fg_dispatch(VkCommandBuffer cmd, int pass, VkDescriptorSet set, const fg_push &pc, uint32_t w, uint32_t h)
{
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_fg_pipe[pass]);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_fg_playout[pass], 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(cmd, g_fg_playout[pass], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, (w + 7u) / 8u, (h + 7u) / 8u, 1);
}

/* flip intervals against the game's frame time (mvfg_record): blocks, summed |difference| in us against this block's
 * frame time and the last one's */
static uint64_t g_fg_clock_n = 0, g_fg_clock_err_us[2] = {0, 0};

/* the last generator round, for a second one in the same block (vr.inc's third frame on the headset's refresh) */
static struct
{
    uint64_t seq, count;
    fg_push pc;
    uint32_t lw[FG_LEVELS + 1], lh[FG_LEVELS + 1];
} g_fg_round = {~0ull, 0, {}, {}, {}};
static uint64_t g_fg_extra_rounds = 0;

/* the worker, in place of LSFG's Record: true when this block writes `gens` generated frames into output set target,
 * at times t0 (and t1) between the last real frame (0) and this one (1) */
static bool mvfg_record(VkCommandBuffer cmd, uint64_t seq, uint32_t gens, uint32_t target, float t0, float t1)
{
    const uint64_t count = g_backend->Advance();
    uint32_t words[3][8];
    uint64_t in[22];
    if (!mv_snapshot(words, in))
    {
        g_fg_last_seq = ~0ull;
        return false;
    }
    ps5vk_gta6_set_raw_view(g_mv_views[0], words[0]);
    ps5vk_gta6_set_raw_view(g_mv_views[1], words[1]);
    { /* the game's own clock: its upscaler input +0x38 is the frame time in ms (FSR2's frameTimeDelta; console
       * 2026-12-01: 24.7 .. 25.4 against flips 25.00 apart). Logged for the first blocks, and how far the flip
       * intervals the headset's frame times come from stray from it, against this block's and the last one's */
        static uint64_t s_last = 0;
        static uint32_t s_logs = 0;
        static float s_dt_last = 0.0f;
        const uint64_t now = tsc();
        float f[4];
        memcpy(f, &in[6], sizeof(f));
        const double flip_ms = s_last ? (double)TSC_NS(s_last, now) / 1e6 : 0.0;
        if (s_last && s_logs < 24)
        {
            s_logs++;
            flog("/data/gta6-worker.txt",
                 "clock: block %llu flip-to-flip %.2f ms | in+0x30 %08x %08x %08x %08x = %g %g %g %g\n",
                 (unsigned long long)seq, flip_ms, (unsigned)in[6], (unsigned)(in[6] >> 32), (unsigned)in[7],
                 (unsigned)(in[7] >> 32), (double)f[0], (double)f[1], (double)f[2], (double)f[3]);
        }
        if (flip_ms > 5.0 && flip_ms < 100.0 && f[2] > 5.0f && f[2] < 100.0f && s_dt_last > 5.0f && s_dt_last < 100.0f)
        {
            g_fg_clock_n++;
            g_fg_clock_err_us[0] += (uint64_t)(fabs(flip_ms - (double)f[2]) * 1000.0);
            g_fg_clock_err_us[1] += (uint64_t)(fabs(flip_ms - (double)s_dt_last) * 1000.0);
        }
        s_dt_last = f[2];
        s_last = now;
    }
    if (gens < 1 || gens > 2)
        gens = 1;
    /* Extract live render dimensions (DRS-aware) from the motion-vector RDNA2 image descriptor */
    uint32_t rw = (((words[0][2] & 0x3fffu) << 2) | (words[0][1] >> 30)) + 1u;
    uint32_t rh = ((words[0][2] >> 14) & 0x3fffu) + 1u;
    if (rw < 640u || rw > FG_RW || rh < 360u || rh > FG_RH)
    {
        rw = FG_RW;
        rh = FG_RH;
    }
    /* Extract live camera near plane in metres from upscaler input +0x40 (low 32 bits of in[8]) */
    float near_z = 0.05f;
    {
        const uint32_t nb = (uint32_t)(in[8] & 0xffffffffu);
        float cand = 0.0f;
        memcpy(&cand, &nb, sizeof(cand));
        if (cand >= 0.005f && cand <= 5.0f)
            near_z = cand;
    }
    {
        static uint32_t s_rw, s_rh, s_near, s_logs;
        uint32_t nbits;
        memcpy(&nbits, &near_z, sizeof(nbits));
        nbits &= ~7u; /* VR step 3 tags each frame in the lowest 3 bits (vr.inc vr_cam_hook) */
        if ((rw != s_rw || rh != s_rh || nbits != s_near) && s_logs < 40)
        {
            s_logs++;
            flog("/data/gta6-worker.txt", "live: mvfg render %ux%u, near plane %.4f m (raw +0x40 %08x)\n", rw, rh,
                 (double)near_z, (unsigned)(in[8] & 0xffffffffu));
        }
        s_rw = rw, s_rh = rh, s_near = nbits;
    }
    uint32_t lw[FG_LEVELS + 1], lh[FG_LEVELS + 1];
    for (int l = 0; l <= FG_LEVELS; l++)
    {
        lw[l] = l == 0 ? rw : (lw[l - 1] + 1u) / 2u;
        lh[l] = l == 0 ? rh : (lh[l - 1] + 1u) / 2u;
    }
    fg_push pc = {};
    pc.seq = (uint32_t)seq;
    pc.ntimes = gens;
    pc.t0 = t0;
    pc.t1 = t1;
    pc.hud_mask = (g_fg_hud_mask ? 1u : 0u) | (g_fg_hdr ? 2u : 0u); /* bit 1: 10-bit display buffers (mvfg.comp) */
    pc.rw = rw;
    pc.rh = rh;
    pc.sx = (float)FG_OW / (float)rw;
    pc.sy = (float)FG_OH / (float)rh;
    pc.near_z = near_z;
    g_fg_block_count = count;
    g_fg_block_rw = rw;
    g_fg_block_rh = rh;
    g_fg_block_near = near_z;
    {
        const uint32_t vb = (uint32_t)(in[9] & 0xffffffffu);
        float vfov = 0.0f;
        memcpy(&vfov, &vb, sizeof(vfov));
        g_fg_block_vfov = vfov > 0.1f && vfov < 3.0f ? vfov : 0.0f;
    }
    g_fg_head.applied = g_fg_head.on && g_fg_block_vfov > 0.0f;
    if (g_fg_head.applied)
    {
        pc.hud_mask |= 4u;
        memcpy(pc.q_ab, g_fg_head.q_ab, sizeof(pc.q_ab));
        memcpy(pc.q_prev, g_fg_head.q_prev, sizeof(pc.q_prev));
        pc.tan_[1] = tanf(0.5f * g_fg_block_vfov);
        pc.tan_[0] = pc.tan_[1] * (float)rw / (float)rh;
    }
    /* did the game run its upscaler (new motion) since the last block? */
    const uint64_t calls = g_mv_calls;
    const uint64_t new_calls = calls - g_fg_calls_seen;
    g_fg_calls_seen = calls;
    g_fg_call_hist[new_calls < 3 ? new_calls : 3]++;
    g_fg_zero_run = new_calls ? 0u : g_fg_zero_run + 1u;
    const bool stale = g_fg_stale_on && g_fg_zero_run >= FG_STALE_RUN;
    g_fg_stale_blocks += stale;
    const uint64_t cuts = g_mv_cuts;
    const bool cut = g_fg_cut_on && cuts != g_fg_cuts_seen && new_calls != 0;
    g_fg_cuts_seen = cuts;
    g_fg_cut_blocks += cut;
    pc.stale = (stale ? 1u : 0u) | (cut ? 2u : 0u);
    fg_dispatch(cmd, 0, g_fg_set_snap, pc, rw, rh); /* frame seq+1's motion + depth into its slot */
    const bool can = g_fg_last_seq == seq - 1 && count >= 1;
    g_fg_last_seq = seq;
    g_fg_blocks++;
    if (!can)
        return false;
    if (g_fg_stab_on)
    {
        const bool hist = g_fg_stab_seq == seq - 1 && g_fg_stab_rw == rw && g_fg_stab_rh == rh && !cut;
        g_fg_stab_cur ^= 1u;
        pc.stab = FG_STAB_ON | (hist ? FG_STAB_HIST : 0u) | (g_fg_stab_cur ? FG_STAB_CUR1 : 0u) |
                  ((uint32_t)(g_fg_stab_new * 255.0f + 0.5f) << 8) | /* bits 8..15: this frame's share x 255 */
                  ((g_fg_stab_hold & 255u) << 16);                  /* bits 16..23: the hold's frames */
        g_fg_stab_seq = seq;
        g_fg_stab_rw = rw;
        g_fg_stab_rh = rh;
        g_fg_stab_blocks++;
        g_fg_stab_fresh += !hist;
    }
    fg_dispatch(cmd, 1, g_fg_set_prep, pc, rw, rh);
    fg_dispatch(cmd, 2, g_fg_set_scatter, pc, rw, rh);
    fg_dispatch(cmd, 3, g_fg_set_scatter2, pc, rw, rh);
    for (uint32_t h = 0; h < gens; h++)
    {
        for (int l = 0; l < FG_LEVELS; l++)
        {
            pc.rw = lw[l];
            pc.rh = lh[l];
            pc.dw = lw[l + 1];
            pc.dh = lh[l + 1];
            fg_dispatch(cmd, 4, g_fg_set_down[h][l], pc, lw[l + 1], lh[l + 1]);
        }
        for (int l = FG_LEVELS - 1; l >= 0; l--)
        {
            pc.rw = lw[l];
            pc.rh = lh[l];
            pc.dw = lw[l + 1];
            pc.dh = lh[l + 1];
            fg_dispatch(cmd, 5, g_fg_set_up[h][l], pc, lw[l], lh[l]);
        }
    }
    pc.rw = rw;
    pc.rh = rh;
    /* pass 7: one invocation on the first resolve's set (its frames A and B) -> tags.tag[3] for both resolves */
    if (pc.hud_mask & 1u)
        fg_dispatch(cmd, 7, g_fg_set_resolve[count % 3][0][target & 1], pc, 1, 1);
    for (uint32_t g = 0; g < gens; g++)
    {
        pc.t = g == 0 ? pc.t0 : pc.t1;
        pc.half_ = g;
        fg_dispatch(cmd, 6, g_fg_set_resolve[count % 3][g][target & 1], pc, FG_OW, FG_OH);
    }
    g_fg_round.seq = seq;
    g_fg_round.count = count;
    g_fg_round.pc = pc;
    memcpy(g_fg_round.lw, lw, sizeof(lw));
    memcpy(g_fg_round.lh, lh, sizeof(lh));
    g_fg_gen_blocks++;
    return true;
}

/* a second round in the same block, after mvfg_record's: one more frame at time t into output 0 of set `target`,
 * once whatever read that output's first frame has run (the driver orders the dispatches in the stream). Prep clears
 * the keys and level 0 the round scatters into, and its dilation of the same snapshot comes out the same; the HUD
 * tags (pass 7) are the block's already. */
static bool mvfg_record_extra(VkCommandBuffer cmd, uint64_t seq, uint32_t target, float t)
{
    if (g_fg_round.seq != seq)
        return false;
    fg_push pc = g_fg_round.pc;
    pc.stab = 0u; /* the block's steadied depth is written: this round's prep leaves it */
    const uint32_t *lw = g_fg_round.lw, *lh = g_fg_round.lh;
    pc.ntimes = 1;
    pc.t0 = t;
    pc.rw = lw[0];
    pc.rh = lh[0];
    fg_dispatch(cmd, 1, g_fg_set_prep, pc, lw[0], lh[0]);
    fg_dispatch(cmd, 2, g_fg_set_scatter, pc, lw[0], lh[0]);
    fg_dispatch(cmd, 3, g_fg_set_scatter2, pc, lw[0], lh[0]);
    for (int l = 0; l < FG_LEVELS; l++)
    {
        pc.rw = lw[l];
        pc.rh = lh[l];
        pc.dw = lw[l + 1];
        pc.dh = lh[l + 1];
        fg_dispatch(cmd, 4, g_fg_set_down[0][l], pc, lw[l + 1], lh[l + 1]);
    }
    for (int l = FG_LEVELS - 1; l >= 0; l--)
    {
        pc.rw = lw[l];
        pc.rh = lh[l];
        pc.dw = lw[l + 1];
        pc.dh = lh[l + 1];
        fg_dispatch(cmd, 5, g_fg_set_up[0][l], pc, lw[l], lh[l]);
    }
    pc.rw = lw[0];
    pc.rh = lh[0];
    pc.t = t;
    pc.half_ = 0;
    fg_dispatch(cmd, 6, g_fg_set_resolve[g_fg_round.count % 3][0][target & 1], pc, FG_OW, FG_OH);
    g_fg_extra_rounds++;
    return true;
}
