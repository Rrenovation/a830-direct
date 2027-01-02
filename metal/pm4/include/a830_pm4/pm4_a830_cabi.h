/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* C ABI wrapper matching UniXNU-NativeMetal pm4_a740_cabi.h at the command_batch.h seam,
 * backed by W2's Adreno 830 (Gen8, 0x44050001) a830_pm4_encoder.c.
 */
#ifndef NATIVE_METAL_PM4_A830_CABI_H
#define NATIVE_METAL_PM4_A830_CABI_H

#include <stddef.h>
#include <stdint.h>

#include "a830_pm4/command_batch.h"
#include "a830_pm4/fence_contract.h"
#include "a830_pm4/resource_contract.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NM_PM4_EMIT_FLAG_GMEM_IB2 (1u << 0)
#define NM_PM4_EMIT_FLAG_NO_RELOC_TABLES (1u << 1)

#define NM_PM4_LRZ_MAX_SLOTS 12u
#define NM_PM4_LRZ_TRACKER_FLAG_DISABLE_CROSS_PASS (1u << 0)

typedef struct NmPm4LrzSlot {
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
} NmPm4LrzSlot;

typedef struct NmPm4LrzTracker {
    uint64_t seq;
    uint32_t slot_bytes;
    uint32_t flags;
    NmPm4LrzSlot slots[NM_PM4_LRZ_MAX_SLOTS];
} NmPm4LrzTracker;

typedef struct NmPm4EmitConfig {
    uint32_t max_dwords_per_ib;
    uint32_t max_bo_refs_per_ib;
    uint32_t max_relocs_per_ib;
    uint32_t max_segments;
    uint32_t chip_id;
    uint32_t flags;
    uint64_t lrz_scratch_va;
    uint32_t lrz_scratch_bytes;
    uint32_t reserved_lrz;
    NmPm4LrzTracker *lrz_tracker;
    uint64_t vsc_bo_va;
    uint32_t vsc_bo_bytes;
    uint32_t reserved_vsc;
} NmPm4EmitConfig;

typedef struct NmPm4Ib2Patch {
    uint32_t segment_index;
    uint32_t ib1_word_offset;
    uint32_t ib2_word_offset;
    uint32_t ib2_word_count;
} NmPm4Ib2Patch;

typedef struct NmPm4SegmentedResult {
    uint32_t *words;
    uint32_t word_count;
    NmIbSegmentDesc *segments;
    uint32_t segment_count;
    NmResourceToken *bo_refs;
    uint32_t bo_ref_count;
    NmRelocEntry *relocs;
    uint32_t reloc_count;
    NmFenceDependency *fences;
    uint32_t fence_count;
    uint32_t *ib2_words;
    uint32_t ib2_word_count;
    NmPm4Ib2Patch *ib2_patches;
    uint32_t ib2_patch_count;
} NmPm4SegmentedResult;

typedef struct NmPm4FlexStats {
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
} NmPm4FlexStats;


/* Active Gen8 (A830) C ABI entry points */
/* Zero-copy in-process borrowed emitter directly consuming NmCommandRecord[] + payload[]. */
NmEmitStatus nm_pm4_a830_emit_records_inprocess_borrowed(const NmCommandRecord *commands,
                                                         uint32_t command_count,
                                                         const uint8_t *payload,
                                                         size_t payload_bytes,
                                                         uint32_t batch_flags,
                                                         uint64_t expected_as_generation,
                                                         uint64_t batch_id,
                                                         const NmPm4EmitConfig *config,
                                                         NmPm4SegmentedResult *out_result);
void nm_pm4_a830_release_borrowed(void);
const char *nm_pm4_a830_last_error_detail(void);
int nm_pm4_a830_take_last_failure(char *site, uint32_t cap, uint32_t *out_ci, uint32_t *out_op);
NmEmitStatus nm_pm4_a830_compile_pso_draw_state(
    const NmRenderPipelinePayload *pl,
    const NmRenderPipelineMrtExtPayload *mrt_ext,
    const NmRenderPipelineLinkageExtPayload *link_ext,
    const NmRenderPipelineExt2Payload *ext2,
    uint32_t *out_words, uint32_t out_capacity_words, uint32_t *out_word_count);
void nm_pm4_a830_get_flex_stats(NmPm4FlexStats *out_stats);
void nm_pm4_a830_reset_pass_emit_stats(void);

#ifdef __cplusplus
}
#endif

#endif /* NATIVE_METAL_PM4_A830_CABI_H */
