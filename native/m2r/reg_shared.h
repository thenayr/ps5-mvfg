/* reg_shared.h - shared between the RegisterBuffers2 hook (inside GTA VI) and the arm/read payload.
 * Lives in the unused tail of the game's .bss. The hook rides along with the game's own buffer registration: it lets the
 * game's call run, then registers our extra buffers in the same instant using the game's own attribute pointer. */
#pragma once
#include <stdint.h>

#define REG_MAGIC UINT64_C(0x6765526d36415447)       /* identifies our resident struct */
#define REG_PLACEHOLDER UINT64_C(0x5a5a4d52425a5a5a) /* movabs immediate in reghook.c, patched to the struct address */
/* The reghook runs at the game's startup RegisterBuffers2, where large direct allocations succeed
 * (m2inj allocs 132 MB of buffers there). It ALSO pre-allocates the module's load region here, early,
 * so the loader never has to allocate it late from a spawned thread (which EAGAINs on 13.00 despite
 * free memory - a late/thread-context failure). 32 MiB covers the ~21 MB module with margin. */
#define MOD_REGION_BYTES UINT64_C(0x2000000)
/* the driver's device-memory pool, mapped early by the reghook: up to 1.25 GiB (LSFG's bring-up needs ~1 GB),
 * capped by what stays free above the game (reghook.c). type 12 = GPU host-visible (the driver's proven type). */
#define MOD_POOL_BYTES UINT64_C(0x50000000)
/* The game's direct-memory map (allocmon, 13.60 native; the same addresses as 13.00): first-fit from 0, type-11
 * blocks up to GAME_LOW_END, then the TileHeap - ONE contiguous WC_GARLIC block of TILEHEAP_ORIG bytes (eboot
 * 0x85443a2, int 0x41 when it fails) - then a GAME_MID_BLOCK block (its call is not in allocmon's log: the gap it
 * fills), then a 13 MiB type-11 block. That ends at 0x34ce00000 of dms 0x355600000: 136 MiB free, too little for
 * the driver pool. So the payload shrinks the TileHeap by TILEHEAP_SHRINK (its peak use measured in the world:
 * 4.2 GiB of 6.1) and the reghook stacks our memory from dms down (reghook.c). Anything of ours inside the game's
 * run pushes one of its later blocks out: black screen after the splash, or SIGBUS in System Init.
 * reg_shared.tileheap_bytes carries the TileHeap size the game will actually ask for. */
#define MOD_SEARCH_START INT64_C(0x200000000) /* fallback: no dms getter */
#define MOD_SEARCH_END INT64_C(0x340000000)
#define GAME_LOW_END INT64_C(0x190e00000)
#define TILEHEAP_ORIG INT64_C(0x185c00000)
#define TILEHEAP_SHRINK INT64_C(0x60000000) /* 1536 MiB */
#define GAME_MID_BLOCK INT64_C(0x35800000)
#define GAME_TOP_BLOCK_BYTES INT64_C(0xd00000)
/* keep this much unused above the game's total: it allocates more after its boot blocks (outside allocmon's log).
 * Runs that left it 130 MiB or less stalled at boot (black screen); 136 (nothing of ours) and 1288 MiB worked. */
#ifndef TOP_MARGIN
#define TOP_MARGIN INT64_C(0x10000000) /* 256 MiB */
#endif
/* type 12 = display/host-visible direct memory: the type that actually allocates on 13.00 after the
 * game's big block (type 0 WB_ONION returns EAGAIN from the same thread and range). The 11.40 driver
 * used type 12 for its device memory too, and PS5SX2 uses it on this console for CPU-heavy memory.
 * Type 11 (the game's own GPU-block type) is NOT CPU-cached: run fg60-run4's loop CPU-copied 33 MB
 * into/out of a type-11 pool in ~94 ms (~350 MB/s; 11.40 type 12: ~3.5 ms), so only 2.2 generated
 * frames/s. Item 36's "type-12 pool crashes the game" has no fault in its klog (only the close-time
 * suspend timeout), and its type-12 1 GiB allocation itself succeeded at the game's big call. */
#ifndef MOD_POOL_TYPE
#define MOD_POOL_TYPE 12
#endif

/* The second allocator's GOT slot and its unresolved (lazy PLT) value, eboot-relative (PPSA38500).
 * Firmware-independent: these are offsets in the game, not in a system library. */
#define REG_VA_GOT2 0xa3eb400u
#define REG_VA_GOT2_LAZY 0x8f68c96u
#define REG_VA_EBOOT_END 0xe7c8000u
/* Where our code and data go in the game image, eboot-relative. The only spare room is past the text's end, in its
 * last page (0x8f692dc..0x8f6c000, zero-filled, executable), and past .bss in the data's last page
 * (0xe7c54e8..0xe7c8000). VI-Patch (github.com/ZiZc3/VI-Patch, 01.002.001) uses parts of both, so ours fit around
 * its: code 0x8f692e0..0x8f6a5fa (First person, No clothing, Mandy, Vicky, Ultrawide, FOV, Weather fix),
 * 0x8f6b880..0x8f6b992 (Unlock hidden settings), 0x8f6bfa8..0x8f6bff8 (FOV); data 0xe7c7010..0xe7c72c0 (Unlock
 * hidden settings), 0xe7c7f00..0xe7c7f8c (Weather fix, FOV). 0x8f6be60..0x8f6bfa8 is left to other patches (167 bytes
 * of it in use by a local "Prone" patch). The game check (native/one/checks.inc) requires both code ranges below to
 * be untouched padding. */
#define LAYOUT_CODE_A 0x8f6a600u     /* the reghook blob (<= 0xf80), then the threadblob's SetFlip hook */
#define LAYOUT_CODE_A_END 0x8f6b880u
#define LAYOUT_CODE_B 0x8f6b9a0u     /* the threadblob's thread part, then native/one's world-wait stub */
#define LAYOUT_CODE_B_END 0x8f6be60u
#define REG_VA_CAVE LAYOUT_CODE_A    /* m2inj writes the reghook blob here */
#define REG_BLOB_MAX 0xf80u          /* m2r/build.sh checks the blob against it */
#define TB_VA (REG_VA_CAVE + REG_BLOB_MAX) /* threadblob offset 0: the SetFlip hook (.text.sf) */
#define TB_SF_MAX (LAYOUT_CODE_A_END - TB_VA) /* 0x300: the SetFlip hook part must end here */
#define TB_THREAD_OFF (LAYOUT_CODE_B - TB_VA) /* 0x420: .text.thread (m3b2/threadblob.ld places it there) */
#define ONE_VA_STUB 0x8f6be40u       /* native/one's 21-byte world-wait stub, after the thread part (<= 0x4a0 bytes) */
#define LAYOUT_DATA 0xe7c5500u       /* our data: 0xe7c5500..0xe7c7000 */
#define LAYOUT_DATA_END 0xe7c7000u
#define MV_VA_PUB LAYOUT_DATA        /* the module's published upscaler inputs (mvview.inc struct mv_pub, 0xd8) */
#define REG_VA_SHARED 0xe7c5800u     /* reg_shared */
/* reg_shared's page; alloc_shared (m3b3c) follows it. h2[] runs past the page if all 64 entries fill, so the hook
 * stops logging at the last entry that fits. */
#define REG_SHARED_PAGE 0x1000u
#define ALLOC_VA_SHARED (REG_VA_SHARED + REG_SHARED_PAGE) /* alloc_shared (m3b2/alloc_shared.h, 0x220) */
#define ONE_VA_COUNT (LAYOUT_DATA_END - 8u) /* the world-wait stub's call counter */
/* VR step 3 (the game camera follows the head, VR-DESIGN.md §6): native/one writes, after the world check, a jump at
 * VR_VA_CAM_SITE in GTA's camera-to-viewport function (0xa776f0) into a 28-byte stub at VR_VA_CAM_STUB. The stub
 * runs the replaced instruction and goes on unless VR_VA_CAM_SLOT holds the module's entry (vr.inc vr_cam_entry),
 * which turns the function's stack copy of the camera frame by the head pose. VR_VA_CAM_OK holds VR_CAM_OK_MAGIC once
 * all of it is in: the module arms the slot only then. The stub sits in the text's spare room past a local "Prone"
 * patch (0x8f6be60..0x8f6bf07) and a local "No clothing" (0x8f6bf10..0x8f6bf68), before VI-Patch's FOV
 * (0x8f6bfa8); the slot and marker in our data between the published inputs (0xd8 bytes) and reg_shared. */
#define VR_VA_CAM_SITE 0xa784ccu   /* mov rax, [rbx+0x258] (7 bytes): the stack frame is complete, none of it used yet */
#define VR_CAM_SITE_LEN 7u
#define VR_VA_CAM_STUB 0x8f6bf70u
#define VR_CAM_STUB_LEN 28u
#define VR_VA_CAM_SLOT (REG_VA_SHARED - 0x10u)
#define VR_VA_CAM_OK (REG_VA_SHARED - 0x8u)
#define VR_CAM_OK_MAGIC UINT64_C(0x314b4f4d41435256) /* "VRCAMOK1" */
_Static_assert(MV_VA_PUB + 0xd8u <= VR_VA_CAM_SLOT, "the camera hook's slot overlaps the published inputs");
_Static_assert(VR_VA_CAM_STUB >= 0x8f6bf68u && VR_VA_CAM_STUB + VR_CAM_STUB_LEN <= 0x8f6bfa8u,
               "the camera stub is not in the free spare room");
/* hook2's fixed offset in the reghook blob (reghook.ld places it, build.sh checks it, m2inj arms cave + this).
 * 0xC80, not the original 0xC00: reg_entry grew past 0xC00 with clang 21 (3082 bytes); hook2 (677) still ends
 * before REG_BLOB_MAX. */
#define REG_HOOK2_OFF 0xC80u

struct reg_shared {
    uint64_t magic;
    uint64_t orig_register; /* original GOT value for sceVideoOutRegisterBuffers2 */
    uint64_t fn_alloc;      /* sceKernelAllocateDirectMemory (the scan-out buffers) */
    uint64_t fn_map;        /* sceKernelMapDirectMemory */
    uint64_t fn_mmap;       /* mmap - for the module region (CPU/flexible memory, NOT display memory:
                             * a 32 MB type-12 direct alloc here black-screens the 13.00 compositor) */
    uint64_t want_expand;   /* 1 = allocate + append our buffers when the game next registers */
    uint64_t nbuf;          /* how many buffers to append (<= 6) */
    uint64_t buf_bytes;     /* bytes per buffer */
    uint64_t mirror_rec;    /* 1 = our appended record copies the game's buffer-0 record (meta/r0/r1),
                             * only .data swapped to ours (13.00 diag: meta=0 may blank video) */
    uint64_t want_mod_region; /* 1 = pre-allocate the module region in the hook (default); 0 = skip it
                               * (control: 13.00 add0 black-screens with it, so isolate the alloc) */
    uint64_t mod_mem_type;    /* direct-memory type for the module region (0 = mmap/CPU instead).
                               * The driver needs GPU-window DIRECT memory (handoff fix #1: mmap fails /
                               * the driver can't run from it). type 12 is the DISPLAY type and
                               * black-screens 13.00; try a non-display type (e.g. 0 = WB_ONION). */
    /* written by the hook */
    uint64_t seen_calls;    /* how many times the game called RegisterBuffers2 since arming */
    uint64_t last[5];       /* handle, setIndex, startIndex, count, attr of the most recent game call */
    uint64_t alloc_done;
    int64_t alloc_rc[6];
    int64_t map_rc[6];
    uint64_t buf_phys[6];
    uint64_t buf_virt[6];
    int64_t game_rc;        /* rc of the combined registration (or the fallback original) */
    uint64_t expanded;      /* 1 = the combined game+ours registration succeeded */
    int64_t expand_rc;      /* rc of the combined call */
    uint64_t our_start;     /* the buffer index our buffers got (game's count) */
    uint64_t final_count;   /* total buffers registered in the combined call */
    uint64_t fallback;      /* 1 = combined call failed, fell back to the game's original call */
    uint64_t game_bufs[2];  /* the game's own buffer .data addresses of its LATEST registration (read live) */
    uint64_t raw_rec[12];   /* the first 96 bytes of the game's buffer-record array, as the hook saw it,
                             * so we can read 13.00's actual record stride/layout (11.40 was 0x20 = 4 u64) */
    /* the module's load region, pre-allocated early by the hook (MOD_REGION_BYTES). 0 = not allocated. */
    uint64_t mod_region;        /* virt address the module loads at (ldbase) */
    uint64_t mod_region_bytes;  /* its size (MOD_REGION_BYTES) */
    int64_t mod_alloc_rc;       /* sceKernelAllocateDirectMemory rc for it */
    int64_t mod_map_rc;         /* sceKernelMapDirectMemory rc for it */
    /* the driver's device-memory pool, mapped early (type 12, GPU host-visible) */
    uint64_t pool_base;
    uint64_t pool_bytes;
    int64_t pool_alloc_rc;
    int64_t pool_map_rc;
    /* 13.00 top-placement: the game's direct-memory size at registration, the availability probe,
     * and where the pool actually landed. Appended so every earlier offset stays put. */
    uint64_t fn_dms;        /* resolved sceKernelGetDirectMemorySize (0 = unavailable) */
    uint64_t fn_avail;      /* resolved sceKernelAvailableDirectMemorySize (0 = unavailable) */
    int64_t dms;            /* the value the hook measured in the game process */
    int64_t avail_rc;       /* rc of the availability probe over [0, dms) */
    uint64_t avail_size;    /* largest free run the probe reported */
    int64_t avail_phys;     /* its physical address */
    uint64_t pool_phys;     /* physical address of the pool */
    uint64_t top_use;       /* bytes we placed at the top (region + pool) */
    /* second allocator (the 6.2 GiB call's import; 0x800299610 on 13.00 only - a system-library address,
     * different on every firmware, so it is never hardcoded: fn_alloc2 = 0 means "read the GOT slot live at
     * registration, and skip hook2 if it is still unresolved"). Patched into its GOT slot at
     * registration and hooked on the game's MAIN thread, where sceKernelAvailableDirectMemorySize
     * actually works (the flip thread returns ENOMEM even with 7 GiB free). Every call and the free
     * space after it is logged here. */
    uint64_t fn_alloc2;
    uint64_t fn_mprotect;
    uint64_t got2;
    uint64_t hook2_addr;
    uint64_t h2_installed;
    uint64_t h2_seq;
    uint64_t h2_n;
    uint64_t h2_total;      /* sum of sizes seen by hook2 (to trigger after the type-11 total) */
    uint64_t late_done;     /* hook2 has attempted the post-big-block allocation */
    /* The game may register its display buffers more than once (11.60; HDR on 13.00): a later registration
     * of the same handle/set/start gets ours appended again, otherwise the frame loop's indices 2..5 vanish
     * (flips fail 0x8029000a). expand_count counts the combined calls; expand_rc holds the latest rc,
     * expand_first_rc the first. */
    uint64_t expand_count;  /* combined (game + ours) registrations made */
    int64_t expand_first_rc; /* rc of the first one (expand_rc holds the latest) */
    /* Identity of the registration our buffers were first appended to; a different set is left alone. */
    uint64_t first_handle;
    uint64_t first_set;
    uint64_t first_start;
    /* The attribute struct copied at CALL time (the game's pointer is stale later); attr0 = first call,
     * attr1 = latest. The pixel-format word tells SDR from HDR. */
    uint64_t attr0[8];
    uint64_t attr1[8];
    uint64_t first_attr_seen;
    /* direct-memory types of our appended display buffers and of the driver pool (m2inj: BUF_MEM_TYPE,
     * MOD_POOL_TYPE), and the TileHeap size the game will ask for (TILEHEAP_ORIG, less TILEHEAP_SHRINK once
     * applied). Before h2[]: the struct's tail runs past REG_SHARED_PAGE into alloc_shared, which the loader
     * overwrites later. */
    uint64_t buf_mem_type;
    uint64_t pool_mem_type;
    int64_t tileheap_bytes;
    struct h2_ent {
        uint64_t size, start, end, phys;
        int32_t type;
        int32_t rc;
        int64_t avail_rc;
        uint64_t avail_size;
        int64_t avail_phys;
    } h2[64];
};
