/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* C ABI wrapper matching UniXNU-NativeMetal pm4_a740_cabi.h at the command_batch.h seam,
 * backed by W2's Adreno 830 (Gen8, 0x44050001) a830_pm4_encoder.c.
 */
#ifndef A830_PM4_PM4_A830_CABI_H
#define A830_PM4_PM4_A830_CABI_H

#include <stddef.h>
#include <stdint.h>

#include "a830_pm4/command_batch.h"
#include "a830_pm4/fence_contract.h"
#include "a830_pm4/resource_contract.h"

#ifdef __cplusplus
extern "C" {
#endif

#define A830_PM4_EMIT_FLAG_GMEM_IB2 (1u << 0)
#define A830_PM4_EMIT_FLAG_NO_RELOC_TABLES (1u << 1)

#define A830_PM4_LRZ_MAX_SLOTS 12u
#define A830_PM4_LRZ_TRACKER_FLAG_DISABLE_CROSS_PASS (1u << 0)

typedef struct A830Pm4LrzSlot {
    uint64_t depth_va;
    uint64_t lrz_buf_va;
    uint64_t last_use_seq;
    uint32_t width;
    uint32_t height;
    uint32_t pixel_format;
    uint32_t clear_depth_bits;
    uint8_t valid;
    uint8_t prev_dir;
    uint8_t disable_write_for_rp;
    uint8_t color_written_with_z_test;
    uint32_t reserved;
} A830Pm4LrzSlot;

typedef struct A830Pm4LrzTracker {
    uint64_t seq;
    uint32_t slot_bytes;
    uint32_t flags;
    A830Pm4LrzSlot slots[A830_PM4_LRZ_MAX_SLOTS];
} A830Pm4LrzTracker;

typedef struct A830Pm4EmitConfig {
    uint32_t max_dwords_per_ib;
    uint32_t max_bo_refs_per_ib;
    uint32_t max_relocs_per_ib;
    uint32_t max_segments;
    uint32_t chip_id;
    uint32_t flags;
    uint64_t lrz_scratch_va;
    uint32_t lrz_scratch_bytes;
    uint32_t reserved_lrz;
    A830Pm4LrzTracker *lrz_tracker;
    uint64_t vsc_bo_va;
    uint32_t vsc_bo_bytes;
    uint32_t reserved_vsc;
} A830Pm4EmitConfig;

typedef struct A830Pm4Ib2Patch {
    uint32_t segment_index;
    uint32_t ib1_word_offset;
    uint32_t ib2_word_offset;
    uint32_t ib2_word_count;
} A830Pm4Ib2Patch;

typedef struct A830Pm4SegmentedResult {
    uint32_t *words;
    uint32_t word_count;
    A830IbSegmentDesc *segments;
    uint32_t segment_count;
    A830ResourceToken *bo_refs;
    uint32_t bo_ref_count;
    A830RelocEntry *relocs;
    uint32_t reloc_count;
    A830FenceDependency *fences;
    uint32_t fence_count;
    uint32_t *ib2_words;
    uint32_t ib2_word_count;
    A830Pm4Ib2Patch *ib2_patches;
    uint32_t ib2_patch_count;
} A830Pm4SegmentedResult;

typedef struct A830Pm4FlexStats {
    uint64_t gmem;
    uint64_t sysmem;
    uint64_t by_zero_draw;
    uint64_t by_16x4;
    uint64_t by_small_rt;
    uint64_t by_load_low_draw;
    uint64_t by_max_bins;
    uint64_t by_replay_cap;
    uint64_t by_ds_persist;
    uint64_t by_plan_sysmem;
    uint64_t by_ib_cap;
    uint64_t by_plan_gmem;
} A830Pm4FlexStats;


typedef struct A830Pm4OutputSink {
    void *user_ctx;
    /* Allocates a 64B-aligned IB1 direct-write buffer of at least min_dwords (if possible).
     * Returns CPU pointer (NULL on OOM), sets *out_cap_dwords and *out_iova. */
    uint32_t *(*alloc_ib1)(void *user_ctx, uint32_t min_dwords,
                           uint32_t *out_cap_dwords, uint64_t *out_iova);
    /* Commits the first used_dwords of the active IB1 buffer (used_dwords == 0 cancels). */
    int (*commit_ib1)(void *user_ctx, uint32_t *ptr, uint64_t iova,
                      uint32_t used_dwords, uint32_t seg_flags);
    /* Allocates a 64B-aligned IB2 direct-write buffer for GMEM body / fb_fetch desc. */
    uint32_t *(*alloc_ib2)(void *user_ctx, uint32_t min_dwords,
                           uint32_t *out_cap_dwords, uint64_t *out_iova);
    /* Commits the first used_dwords of the active IB2 buffer. */
    int (*commit_ib2)(void *user_ctx, uint32_t *ptr, uint64_t iova,
                      uint32_t used_dwords);
} A830Pm4OutputSink;

/* Active Gen8 (A830) C ABI entry points */
/* Zero-copy in-process borrowed emitter directly consuming A830CommandRecord[] + payload[]. */
A830EmitStatus a830_pm4_emit_records_inprocess_borrowed(const A830CommandRecord *commands,
                                                         uint32_t command_count,
                                                         const uint8_t *payload,
                                                         size_t payload_bytes,
                                                         uint32_t batch_flags,
                                                         uint64_t expected_as_generation,
                                                         uint64_t batch_id,
                                                         const A830Pm4EmitConfig *config,
                                                         A830Pm4SegmentedResult *out_result);
A830EmitStatus a830_pm4_emit_records_to_sink(
    const A830CommandRecord *cmds,
    uint32_t cmd_count,
    const uint8_t *payload_bytes,
    uint32_t payload_byte_count,
    uint32_t batch_flags,
    uint64_t batch_id,
    uint64_t address_space_generation,
    const A830Pm4EmitConfig *cfg,
    const A830Pm4OutputSink *sink,
    uint32_t *out_segment_count);
/* Single-shot direct fence emitter skipping batch/EmitContext setup (for encodeSignalEvent /
 * encodeWaitForEvent). is_wait != 0 emits optional CP_WAIT_REG_MEM + gmem_sysmem_barrier;
 * is_wait == 0 emits gmem_sysmem_barrier + optional CP_MEM_WRITE + CP_WAIT_MEM_WRITES. */
A830EmitStatus a830_pm4_emit_fence_direct_to_sink(
    int is_wait,
    uint64_t event_iova,
    uint64_t value,
    const A830Pm4OutputSink *sink);
void a830_pm4_release_borrowed(void);
const char *a830_pm4_last_error_detail(void);
int a830_pm4_take_last_failure(char *site, uint32_t cap, uint32_t *out_ci, uint32_t *out_op);
A830EmitStatus a830_pm4_compile_pso_draw_state(
    const A830RenderPipelinePayload *pl,
    const A830RenderPipelineMrtExtPayload *mrt_ext,
    const A830RenderPipelineLinkageExtPayload *link_ext,
    const A830RenderPipelineExt2Payload *ext2,
    uint32_t *out_words, uint32_t out_capacity_words, uint32_t *out_word_count);
void a830_pm4_get_flex_stats(A830Pm4FlexStats *out_stats);
void a830_pm4_reset_pass_emit_stats(void);

#ifdef __cplusplus
}
#endif

#endif /* A830_PM4_PM4_A830_CABI_H */
