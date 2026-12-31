/* SPDX-License-Identifier: MIT */
/*
 * a830_ring_abi.h -- Sole cross-boundary ABI between A830Direct userspace Metal
 * bundle and XNU Adreno 830v2 HWSCHED kernel driver.
 *
 * Design invariants:
 *   - ZERO Linux MSM DRM ioctl emulation.
 *   - Control plane: 8 fixed-size cold-path IOKit external methods.
 *   - Data plane: lock-free 64B cache-line aligned SPSC submit ring +
 *     direct read-only mapping of A830 HWSCHED hardware timestamps (SOP/EOP)
 *     and KMD status page -> 0 syscalls on active hot path.
 *   - Compiles cleanly as C11 and C++20 on ARM64/ARM64e and x86_64 hosts.
 */
#ifndef A830_RING_ABI_H
#define A830_RING_ABI_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#define A830_STATIC_ASSERT(cond, msg) static_assert((cond), msg)
#else
#define A830_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#endif

#define A830_ABI_MAGIC              0x30333841u /* 'A830' */
#define A830_ABI_VERSION            1u
#define A830_CHIP_ID_A830V2         0x44050001u
#define A830_GMEM_BYTES             (12u * 1024u * 1024u)
#define A830_CCU_COUNT              6u
#define A830_LLCC_GPU_SCID          9u
#define A830_LLCC_GPUHTW_SCID       11u
#define A830_UBWC_VERSION           5u

/* Default power-of-two ring capacity (64 slots = 4 KiB slots + 128B header). */
#define A830_SUBMIT_RING_SLOTS      64u
#define A830_SUBMIT_RING_MASK       (A830_SUBMIT_RING_SLOTS - 1u)
#define A830_MAX_IB_DWORDS          0x000FFFFFu /* Hardware 20-bit IB dword limit */
#define A830_IB_BLOCK_4G            (1ULL << 32)

/* =========================================================================
 * 1. Cold-path Control Plane Selectors (IOKit externalMethod)
 * ========================================================================= */
enum A830ControlMethod {
    A830_METHOD_QUERY_CAPS          = 1,
    A830_METHOD_CREATE_CONTEXT      = 2,
    A830_METHOD_DESTROY_CONTEXT     = 3,
    A830_METHOD_BO_ALLOC            = 4,
    A830_METHOD_BO_FREE             = 5,
    A830_METHOD_IMPORT_IOSURFACE    = 6,
    A830_METHOD_BIND_SCANOUT_UBWC5  = 7,
    A830_METHOD_RING_DOORBELL       = 8, /* Only called if stat->kmd_state == SLEEPING */
    A830_METHOD_IMPORT_USERPTR      = 9, /* Zero-copy caller page pin (requires gpu_coherent=1) */
};

/* Capability feature bits */
enum A830CapFlags {
    A830_CAP_SPLIT_TTBR1            = (1u << 0), /* Global FW/TS in TTBR1, per-process TTBR0 */
    A830_CAP_HUGE_2M_PAGES          = (1u << 1), /* 2 MiB L2 block page promotion */
    A830_CAP_LLCC_OUTER_WB          = (1u << 2), /* MAIR idx3 0xF4 (SCID 9) active */
    A830_CAP_UBWC5_SCANOUT          = (1u << 3), /* DPU UBWC 5.0 zero-copy scanout */
    A830_CAP_HWSCHED_PREEMPT        = (1u << 4), /* RB0 (compositor) preempts RB1 (apps) */
    A830_CAP_HW_TIMESTAMPS_MAP      = (1u << 5), /* Direct RO map of HWSCHED s->timestamps */
    A830_CAP_GPU_COHERENT           = (1u << 6), /* SMMU I/O coherency (gpu_coherent=1): 0-copy userptr + 0 cache flush */
};

/* Context creation flags */
enum A830ContextFlags {
    A830_CTX_PRIO_NORMAL            = 0u,        /* RB1 normal app queue */
    A830_CTX_PRIO_COMPOSITOR        = (1u << 0), /* RB0 high-priority compositor queue */
};

/* BO allocation flags */
enum A830BoFlags {
    A830_BO_WC_LLCC                 = 0u,        /* Default: CPU WC + GPU MAIR idx3 (0xF4 LLCC) */
    A830_BO_IB1                     = (1u << 0), /* Must never cross a 4 GiB boundary */
    A830_BO_READ_ONLY               = (1u << 1), /* GPU read-only PTE */
    A830_BO_NO_EXEC                 = (1u << 2), /* GPU XN bit set (data buffers/textures) */
    A830_BO_UBWC5                   = (1u << 3), /* UBWC 5.0 compressed image buffer */
    A830_BO_CPU_MAP                 = (1u << 4), /* Return cpu_map_token for immediate mapping */
    A830_BO_ALLOW_2M                = (1u << 5), /* Request 2 MiB VA/PA alignment when >= 2 MiB */
};

/* Submit slot flags */
enum A830SubmitFlags {
    A830_SUBMIT_NONE                = 0u,
    A830_SUBMIT_NOTIFY_IRQ          = (1u << 0), /* Request GMU completion interrupt */
    A830_SUBMIT_UBWC5_SCANOUT       = (1u << 1), /* Targets a UBWC 5.0 compressed IOSurface (scanout or app) */
    A830_SUBMIT_UBWC5_WRITE         = (1u << 1), /* Unified alias: GPU wrote UBWC 5.0 layout to target IOSurface */
    A830_SUBMIT_HAS_WAIT_SURFACE    = (1u << 2), /* Respect wait_surface_id / slot_surfs wait_sids[] */
    A830_SUBMIT_WAIT_ALL_READS      = (1u << 3), /* >8 read IOSurfaces: wait for any other slot's pending surface write */
    A830_SUBMIT_LINEAR_SCANOUT      = (1u << 4), /* Explicitly marks target IOSurface as LINEAR on this submit */
    A830_SUBMIT_LINEAR_WRITE        = (1u << 4), /* Unified alias: GPU wrote LINEAR layout to target IOSurface */
};

/* KMD active/sleep state exposed in RO A830StatPage */
enum A830KmdState {
    A830_KMD_SLEEPING               = 0u, /* Userspace must call A830_METHOD_RING_DOORBELL */
    A830_KMD_POLLING                = 1u, /* KMD actively draining ring -> 0 syscall submit */
    A830_KMD_RECOVERING             = 2u, /* GX/GMU reset in progress */
    A830_KMD_FAULTED                = 3u, /* Context isolated or GPU dead */
};

/* Dynamic display/scanout status bits exposed in RO A830StatPage::scanout_flags */
enum A830StatScanoutFlags {
    A830_STAT_SCANOUT_NONE          = 0u,
    A830_STAT_UBWC5_FORCE_LINEAR    = (1u << 0), /* DPU CPU fallback active: render swapchain linearly */
};

/* Authoritative kernel IOSurface memory layout modifier returned by A830_METHOD_IMPORT_IOSURFACE.
 * Low 16 bits encode the active layout; high bits carry kernel-issued surface capability flags. */
enum A830SurfaceLayoutModifier {
    A830_SURFACE_LAYOUT_LINEAR      = 0u,          /* Standard linear pixel layout */
    A830_SURFACE_LAYOUT_UBWC5       = 1u,          /* SM8750 UBWC 5.0 compressed (active GPU/DPU layout) */
    A830_SURFACE_LAYOUT_UBWC5_DEFER = 2u,          /* UBWC 5.0 geometry bound, currently linear until GPU UBWC5 write */
    A830_SURFACE_LAYOUT_MASK        = 0xFFFFu,     /* Mask for active layout kind */
    A830_SURFACE_CAP_UBWC5          = (1u << 16),  /* Kernel MiniIOSurface objectively eligible for UBWC 5.0 */
};

static inline uint32_t a830_surface_layout_kind(uint32_t modifier) {
    return modifier & A830_SURFACE_LAYOUT_MASK;
}

static inline bool a830_surface_cap_ubwc5(uint32_t modifier) {
    return (modifier & A830_SURFACE_CAP_UBWC5) != 0u;
}

/* =========================================================================
 * 2. Fixed-Size Control Plane Wire Records (Little-Endian ARM64)
 * ========================================================================= */

struct A830QueryCapsReply {
    uint32_t abi_version;
    uint32_t chip_id;
    uint32_t gmem_bytes;
    uint32_t ccu_count;
    uint32_t llcc_gpu_scid;
    uint32_t ubwc_version;
    uint32_t cap_flags;
    uint32_t ring_slots;
    uint64_t ttbr0_va_start;
    uint64_t ttbr0_va_end;
    uint64_t max_bo_bytes;
};
A830_STATIC_ASSERT(sizeof(struct A830QueryCapsReply) == 56, "A830QueryCapsReply wire size");

struct A830CreateContextReq {
    uint32_t flags;             /* enum A830ContextFlags */
    uint32_t ring_slots;        /* Must be A830_SUBMIT_RING_SLOTS (64) or 0 for default */
};

struct A830CreateContextReply {
    uint32_t ctx_handle;        /* Kernel context handle */
    uint32_t hw_ctx_id;         /* GMU HWSCHED context ID (1..16) */
    uint32_t asid;              /* Process SMMU 16-bit ASID */
    uint32_t ring_slots;        /* Actual ring slot count */
    uint32_t submit_ring_token; /* clientMemoryForType token: R/W SubmitRing */
    uint32_t hw_ts_token;       /* clientMemoryForType token: RO hardware s->timestamps */
    uint32_t stat_page_token;   /* clientMemoryForType token: RO A830StatPage */
    uint32_t memlimit_mb;       /* Authoritative XNU phys_footprint Jetsam limit in MiB (0 = uncapped) */
};
A830_STATIC_ASSERT(sizeof(struct A830CreateContextReply) == 32, "A830CreateContextReply wire size");

struct A830DestroyContextReq {
    uint32_t ctx_handle;
    uint32_t reserved;
};

struct A830BoAllocReq {
    uint32_t ctx_handle;
    uint32_t flags;             /* enum A830BoFlags */
    uint64_t bytes;             /* Page-aligned size > 0 */
    uint64_t alignment;         /* 0 => auto (4 KiB or 2 MiB if ALLOW_2M & >= 2 MiB) */
};

struct A830BoAllocReply {
    uint64_t bo_handle;
    uint64_t gpu_iova;          /* Guaranteed inside ctx TTBR0; IB1 never crosses 4 GiB */
    uint64_t actual_bytes;
    uint32_t cpu_map_token;     /* 0 if A830_BO_CPU_MAP not requested */
    uint32_t mapping_flags;     /* bit 0: mapped with 2 MiB L2 block(s) */
};
A830_STATIC_ASSERT(sizeof(struct A830BoAllocReply) == 32, "A830BoAllocReply wire size");

struct A830BoFreeReq {
    uint32_t ctx_handle;
    uint32_t reserved;
    uint64_t bo_handle;
    uint64_t last_fence;        /* Last fence referencing this BO; 0 => immediate/safe */
};

struct A830ImportIOSurfaceReq {
    uint32_t ctx_handle;
    uint32_t iosurface_id;
    uint32_t flags;             /* A830_BO_READ_ONLY | A830_BO_UBWC5 */
    uint32_t reserved;
};

struct A830ImportIOSurfaceReply {
    uint64_t bo_handle;
    uint64_t gpu_iova;
    uint64_t bytes;
    uint32_t width;
    uint32_t height;
    uint32_t row_bytes;
    uint32_t pixel_format;
    uint32_t layout_modifier;   /* enum A830SurfaceLayoutModifier (authoritative kernel layout) */
    uint32_t ubwc_pixel_offset; /* UBWC 5.0 pixel plane offset (0 if LINEAR) */
    uint32_t ubwc_pixel_stride; /* UBWC 5.0 pixel plane stride (0 if LINEAR) */
    uint32_t ubwc_meta_stride;  /* UBWC 5.0 metadata plane stride (0 if LINEAR) */
};
A830_STATIC_ASSERT(sizeof(struct A830ImportIOSurfaceReply) == 56, "A830ImportIOSurfaceReply wire size");

#define A830_BIND_UBWC5_DEFER_ACTIVE (1u << 16) /* Bind geometry with activeUbwc5=false until UBWC5 submit */

struct A830BindScanoutUbwc5Req {
    uint32_t ctx_handle;
    uint32_t iosurface_id;
    uint64_t bo_handle;
    uint32_t width;
    uint32_t height;
    uint32_t pixel_offset;      /* Offset to UBWC 5.0 pixel plane (4 KiB aligned) */
    uint32_t pixel_stride;      /* Byte stride of pixel plane */
    uint32_t meta_stride;       /* Byte stride of UBWC 5.0 metadata plane */
    uint32_t format;            /* [15:0]: 0 = BGRA8, 1 = RGBA10A2; bit 16 = A830_BIND_UBWC5_DEFER_ACTIVE */
};

struct A830DoorbellReq {
    uint32_t ctx_handle;
    uint32_t target_write_idx;
};

struct A830ImportUserptrReq {
    uint32_t ctx_handle;
    uint32_t flags;             /* enum A830BoFlags (optional A830_BO_READ_ONLY) */
    uint64_t user_va;           /* 4 KiB page-aligned user virtual address */
    uint64_t bytes;             /* 4 KiB page-aligned byte length */
};
A830_STATIC_ASSERT(sizeof(struct A830ImportUserptrReq) == 24, "A830ImportUserptrReq wire size");

struct A830ImportUserptrReply {
    uint64_t bo_handle;
    uint64_t gpu_iova;          /* Mapped GPU IOVA (4 KiB page-aligned) */
    uint64_t actual_bytes;      /* Wired & mapped byte length */
    uint32_t mapping_flags;     /* A830_BO_READ_ONLY if wired read-only */
    uint32_t _pad;
};
A830_STATIC_ASSERT(sizeof(struct A830ImportUserptrReply) == 32, "A830ImportUserptrReply wire size");

/* =========================================================================
 * 3. Hot-Path Zero-Syscall Shared Memory Layouts (Exact 64B Cache Lines)
 * ========================================================================= */

/*
 * Single submission entry written by userspace and consumed by kernel HFI feeder.
 * Fits in exactly one 64-byte ARM64 cache line.
 */
struct A830SubmitSlot {
    uint64_t ib1_iova;          /* Primary IB1 GPU IOVA (must not cross 4 GiB) */
    uint32_t ib1_dwords;        /* Primary IB1 length in dwords (1..A830_MAX_IB_DWORDS) */
    uint32_t flags;             /* enum A830SubmitFlags */
    uint64_t fence_seq;         /* Monotonic per-context submission fence (1..) */
    uint64_t ib2_iova;          /* Optional secondary IB2 IOVA (0 if chained inside IB1) */
    uint32_t ib2_dwords;        /* Optional secondary IB2 length in dwords */
    uint32_t wait_surface_id;   /* Cross-context IOSurface ID to serialize against (0=none) */
    uint64_t wait_fence_seq;    /* Required writer fence on wait_surface_id */
    uint64_t submit_ts_ns;      /* Userspace mach_continuous/uptime ns for sop-sub telemetry */
    uint64_t target_surface_id; /* Optional written IOSurface ID for SurfaceFence tracking */
};
A830_STATIC_ASSERT(sizeof(struct A830SubmitSlot) == 64, "A830SubmitSlot must be 64 bytes");

/*
 * SPSC Submit Ring header: producer and consumer indices live on SEPARATE
 * 64-byte cache lines to eliminate false sharing between app core and KMD core.
 */
struct A830SubmitRingHeader {
    /* Cache line 0: immutable geometry + producer-owned write cursor & async SurfaceFence table */
    uint32_t magic;             /* A830_ABI_MAGIC */
    uint32_t abi_version;       /* A830_ABI_VERSION */
    uint32_t slot_count;        /* Power of two (A830_SUBMIT_RING_SLOTS) */
    uint32_t slot_mask;         /* slot_count - 1 */
    uint32_t write_idx;         /* Written ONLY by userspace (atomic release) */
    uint32_t pending_surf_cursor; /* Producer-owned cursor into pending_surf[4] */
    uint64_t pending_surf[4];   /* Atomic ((uint64_t)(uint32_t)fence_seq << 32) | iosurface_id */
    uint32_t _pad_prod[2];

    /* Cache line 1: consumer-owned read cursor */
    uint32_t read_idx;          /* Written ONLY by kernel HFI feeder (atomic release) */
    uint32_t hw_submitted_ts;   /* Last HWSCHED timestamp published to GMU s->queue */
    uint32_t _pad_cons[14];
};
A830_STATIC_ASSERT(sizeof(struct A830SubmitRingHeader) == 128, "A830SubmitRingHeader must be 2 cache lines");
A830_STATIC_ASSERT(offsetof(struct A830SubmitRingHeader, pending_surf) == 24, "pending_surf must be 8B-aligned in CL0");
A830_STATIC_ASSERT(offsetof(struct A830SubmitRingHeader, read_idx) == 64, "read_idx on separate cache line");

/*
 * Per-slot multi-surface hazard & write-fence list (exact 64B cache line).
 * Allows backboardd on RB0 to serialize against ALL client IOSurfaces sampled in
 * one compositing CB (up to 8 explicit IDs, or A830_SUBMIT_WAIT_ALL_READS if >8),
 * and lets multi-RT client CBs publish fences for up to 4 written IOSurfaces.
 */
#define A830_SLOT_MAX_WAIT_SURFS    8u
#define A830_SLOT_MAX_WRITE_SURFS   4u
#define A830_RING_PENDING_SURFS     16u

struct A830SlotSurfaces {
    uint32_t wait_count;
    uint32_t write_count;
    uint32_t wait_sids[A830_SLOT_MAX_WAIT_SURFS];
    uint32_t write_sids[A830_SLOT_MAX_WRITE_SURFS];
    uint32_t _pad[2];
};
A830_STATIC_ASSERT(sizeof(struct A830SlotSurfaces) == 64, "A830SlotSurfaces must be 64 bytes");

/*
 * Full shared submit ring page layout:
 *   128B header + 64*64B slots (4096B) + 128B extended pending_surf_ext[12] +
 *   64*64B per-slot surface lists (4096B) = 8448B (fits in 1x16 KiB ARM64 page).
 */
struct A830SubmitRing {
    struct A830SubmitRingHeader hdr;
    struct A830SubmitSlot       slots[A830_SUBMIT_RING_SLOTS];
    uint64_t                    pending_surf_ext[A830_RING_PENDING_SURFS - 4u];
    uint64_t                    _pad_pending_ext[4];
    struct A830SlotSurfaces     slot_surfs[A830_SUBMIT_RING_SLOTS];
};
A830_STATIC_ASSERT(offsetof(struct A830SubmitRing, slots) == 128, "slots aligned to cache line");
A830_STATIC_ASSERT(offsetof(struct A830SubmitRing, slot_surfs) == 4352, "slot_surfs aligned to cache line");
A830_STATIC_ASSERT(sizeof(struct A830SubmitRing) == 8448, "A830SubmitRing total size");

/*
 * Direct read-only view of Adreno 830 HWSCHED hardware timestamp page (`s->timestamps`).
 * Offsets match `adreno8_context.c`: CONTEXT_SOP = 0, CONTEXT_EOP = 8.
 * Userspace reads `eop_ts` directly with ZERO syscalls.
 */
struct A830HwTimestamps {
    uint32_t sop_ts;            /* +0x00: Start-Of-Pipe timestamp written by CP */
    uint32_t _pad0;             /* +0x04 */
    uint32_t eop_ts;            /* +0x08: End-Of-Pipe timestamp written by CP */
    uint32_t _pad1;             /* +0x0C */
};
A830_STATIC_ASSERT(offsetof(struct A830HwTimestamps, sop_ts) == 0, "SOP offset must match hardware");
A830_STATIC_ASSERT(offsetof(struct A830HwTimestamps, eop_ts) == 8, "EOP offset must match hardware");

/*
 * Read-only KMD status page ('STAT') mapped into userspace.
 */
struct A830StatPage {
    uint32_t magic;             /* A830_ABI_MAGIC */
    uint32_t abi_version;       /* A830_ABI_VERSION */
    uint64_t done_fence;        /* Highest 64-bit fence retired by hardware */
    uint64_t gpu_ao_ts;         /* GMU always-on 19.2 MHz counter sample */
    uint32_t kmd_state;         /* enum A830KmdState */
    uint32_t gpu_freq_mhz;      /* Current GX clock in MHz */
    uint32_t recovery_epoch;    /* Incremented on every GX/GMU reset */
    uint32_t fault_count;       /* Per-context fault counter */
    uint64_t last_sop_sub_us;   /* Latest measured submit->SOP latency in us */
    uint64_t scheduled_fence;   /* Highest 64-bit fence published to HWSCHED + surf->drawn stamped */
    uint32_t scanout_flags;     /* enum A830StatScanoutFlags (zero-syscall DPU fallback hint) */
    uint32_t layout_epoch;      /* Monotonic cross-process IOSurface layout epoch (0-syscall cache coherency) */
};
A830_STATIC_ASSERT(sizeof(struct A830StatPage) == 64, "A830StatPage must be 64 bytes");

/* =========================================================================
 * 4. Shared Inline Helpers (Validation & Lock-Free SPSC Ring)
 * ========================================================================= */

static inline bool a830_ib_crosses_4g(uint64_t iova, uint64_t bytes) {
    if (bytes == 0 || iova > UINT64_MAX - bytes) {
        return true;
    }
    return (iova >> 32) != ((iova + bytes - 1ULL) >> 32);
}

static inline bool a830_validate_submit_slot(const struct A830SubmitSlot *s,
                                             uint64_t va_start,
                                             uint64_t va_end) {
    if (!s || s->ib1_dwords == 0 || s->ib1_dwords > A830_MAX_IB_DWORDS) {
        return false;
    }
    if ((s->ib1_iova & 3ULL) != 0) {
        return false;
    }
    uint64_t ib1_bytes = (uint64_t)s->ib1_dwords * 4ULL;
    if (s->ib1_iova < va_start || s->ib1_iova >= va_end || ib1_bytes > va_end - s->ib1_iova) {
        return false;
    }
    if (a830_ib_crosses_4g(s->ib1_iova, ib1_bytes)) {
        return false;
    }
    if (s->ib2_dwords != 0) {
        if (s->ib2_dwords > A830_MAX_IB_DWORDS || (s->ib2_iova & 3ULL) != 0) {
            return false;
        }
        uint64_t ib2_bytes = (uint64_t)s->ib2_dwords * 4ULL;
        if (s->ib2_iova < va_start || s->ib2_iova >= va_end || ib2_bytes > va_end - s->ib2_iova) {
            return false;
        }
    }
    return s->fence_seq != 0;
}

static inline void a830_ring_init(struct A830SubmitRing *ring) {
    ring->hdr.magic               = A830_ABI_MAGIC;
    ring->hdr.abi_version         = A830_ABI_VERSION;
    ring->hdr.slot_count          = A830_SUBMIT_RING_SLOTS;
    ring->hdr.slot_mask           = A830_SUBMIT_RING_MASK;
    ring->hdr.write_idx           = 0u;
    ring->hdr.pending_surf_cursor = 0u;
    ring->hdr.pending_surf[0]     = 0ULL;
    ring->hdr.pending_surf[1]     = 0ULL;
    ring->hdr.pending_surf[2]     = 0ULL;
    ring->hdr.pending_surf[3]     = 0ULL;
    ring->hdr.read_idx            = 0u;
    ring->hdr.hw_submitted_ts     = 0u;
    for (uint32_t i = 0u; i < (A830_RING_PENDING_SURFS - 4u); ++i) {
        ring->pending_surf_ext[i] = 0ULL;
    }
    for (uint32_t i = 0u; i < A830_SUBMIT_RING_SLOTS; ++i) {
        ring->slot_surfs[i].wait_count  = 0u;
        ring->slot_surfs[i].write_count = 0u;
    }
}

/* Pack (iosurface_id, fence_seq_lo) into a single 64-bit atomic word for lock-free async SurfaceFence. */
static inline uint64_t a830_pack_pending_surface(uint32_t surface_id, uint64_t fence_seq) {
    return (((uint64_t)(uint32_t)fence_seq) << 32) | (uint64_t)surface_id;
}

static inline uint64_t *a830_ring_pending_slot_ptr(struct A830SubmitRing *ring, uint32_t i) {
    return (i < 4u) ? &ring->hdr.pending_surf[i] : &ring->pending_surf_ext[i - 4u];
}

static inline const uint64_t *a830_ring_pending_slot_cptr(const struct A830SubmitRing *ring, uint32_t i) {
    return (i < 4u) ? &ring->hdr.pending_surf[i] : &ring->pending_surf_ext[i - 4u];
}

/* Publish a target IOSurface write fence in the 16-slot lock-free table BEFORE a830_ring_push()
 * so MiniIOSurfaceDrawn() and cross-slot hazard checks observe the pending write immediately! */
static inline void a830_ring_publish_pending_surface(struct A830SubmitRing *ring,
                                                     uint32_t surface_id,
                                                     uint64_t fence_seq) {
    if (!ring || surface_id == 0u || fence_seq == 0ULL) {
        return;
    }
    const uint64_t packed = a830_pack_pending_surface(surface_id, fence_seq);
    /* Reuse existing slot for the same surface_id so active surfaces never evict each other. */
    for (uint32_t i = 0u; i < A830_RING_PENDING_SURFS; ++i) {
        uint64_t *p = a830_ring_pending_slot_ptr(ring, i);
        uint64_t cur = __atomic_load_n(p, __ATOMIC_RELAXED);
        if ((uint32_t)cur == surface_id) {
            __atomic_store_n(p, packed, __ATOMIC_RELEASE);
            return;
        }
    }
    uint32_t idx = ring->hdr.pending_surf_cursor & (A830_RING_PENDING_SURFS - 1u);
    ring->hdr.pending_surf_cursor = idx + 1u;
    __atomic_store_n(a830_ring_pending_slot_ptr(ring, idx), packed, __ATOMIC_RELEASE);
}

/* Query highest wraparound-safe 32-bit fence_seq_lo pending for surface_id in this ring. */
static inline bool a830_ring_max_pending_surface_fence(const struct A830SubmitRing *ring,
                                                       uint32_t surface_id,
                                                       uint32_t *out_fence_lo) {
    if (!ring || surface_id == 0u) {
        return false;
    }
    bool found = false;
    uint32_t best = 0u;
    for (uint32_t i = 0u; i < A830_RING_PENDING_SURFS; ++i) {
        uint64_t packed = __atomic_load_n(a830_ring_pending_slot_cptr(ring, i), __ATOMIC_ACQUIRE);
        if ((uint32_t)packed == surface_id) {
            uint32_t f = (uint32_t)(packed >> 32);
            if (!found || (int32_t)(f - best) > 0) {
                best = f;
                found = true;
            }
        }
    }
    if (found && out_fence_lo) {
        *out_fence_lo = best;
    }
    return found;
}

/* Query whether ANY surface write is pending past done_fence_lo (for A830_SUBMIT_WAIT_ALL_READS). */
static inline bool a830_ring_has_any_pending_surface_after(const struct A830SubmitRing *ring,
                                                           uint32_t done_fence_lo) {
    if (!ring) {
        return false;
    }
    for (uint32_t i = 0u; i < A830_RING_PENDING_SURFS; ++i) {
        uint64_t packed = __atomic_load_n(a830_ring_pending_slot_cptr(ring, i), __ATOMIC_ACQUIRE);
        if ((uint32_t)packed != 0u) {
            uint32_t f = (uint32_t)(packed >> 32);
            if ((int32_t)(done_fence_lo - f) < 0) {
                return true;
            }
        }
    }
    return false;
}

/* Lock-free SPSC push with optional multi-surface hazard/write list (userspace producer). */
static inline bool a830_ring_push_ex(struct A830SubmitRing *ring,
                                     const struct A830SubmitSlot *slot,
                                     const struct A830SlotSurfaces *surfs) {
    uint32_t w = __atomic_load_n(&ring->hdr.write_idx, __ATOMIC_RELAXED);
    uint32_t r = __atomic_load_n(&ring->hdr.read_idx, __ATOMIC_ACQUIRE);
    if ((uint32_t)(w - r) >= ring->hdr.slot_count) {
        return false;
    }
    const uint32_t idx = w & ring->hdr.slot_mask;
    ring->slots[idx] = *slot;
    if (surfs) {
        ring->slot_surfs[idx] = *surfs;
    } else {
        ring->slot_surfs[idx].wait_count  = 0u;
        ring->slot_surfs[idx].write_count = 0u;
    }
    __atomic_store_n(&ring->hdr.write_idx, w + 1u, __ATOMIC_RELEASE);
    return true;
}

/* Lock-free SPSC push (userspace producer). Returns false if ring is full. */
static inline bool a830_ring_push(struct A830SubmitRing *ring,
                                  const struct A830SubmitSlot *slot) {
    return a830_ring_push_ex(ring, slot, NULL);
}

/* Lock-free SPSC pop with optional multi-surface list (kernel HFI consumer). */
static inline bool a830_ring_pop_ex(struct A830SubmitRing *ring,
                                    struct A830SubmitSlot *out,
                                    struct A830SlotSurfaces *out_surfs) {
    uint32_t r = __atomic_load_n(&ring->hdr.read_idx, __ATOMIC_RELAXED);
    uint32_t w = __atomic_load_n(&ring->hdr.write_idx, __ATOMIC_ACQUIRE);
    if (r == w) {
        return false;
    }
    const uint32_t idx = r & ring->hdr.slot_mask;
    *out = ring->slots[idx];
    if (out_surfs) {
        *out_surfs = ring->slot_surfs[idx];
    }
    __atomic_store_n(&ring->hdr.read_idx, r + 1u, __ATOMIC_RELEASE);
    return true;
}

/* Lock-free SPSC pop (kernel HFI consumer). Returns false if ring is empty. */
static inline bool a830_ring_pop(struct A830SubmitRing *ring,
                                 struct A830SubmitSlot *out) {
    return a830_ring_pop_ex(ring, out, NULL);
}

#ifdef __cplusplus
}
#endif

#endif /* A830_RING_ABI_H */
