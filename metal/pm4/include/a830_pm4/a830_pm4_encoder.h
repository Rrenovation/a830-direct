/* SPDX-License-Identifier: MIT */
/*
 * a830_pm4_encoder.h — Direct Adreno 830 (Gen8, 0x44050001) PM4 packet
 * encoder, AdrenoPM4Type4/Type7 odd-parity framing & validator, and
 * render pass / draw / 2D blit emitters built directly on a830_contract.h.
 */

#ifndef A830_PM4_A830_H
#define A830_PM4_A830_H

#include "a830_pm4/a830_contract.h"
#include "a830_pm4/a830_hw_regs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Optional surface flags stored in a830_surface_desc_t.flags */
#define A830_SURFACE_FLAG_UBWC   (1u << 0)

/* Mesa compiler/shader_enums.h slot IDs stored in a830_ir3_io_reg_t.slot */
#define A830_IR3_VERT_ATTRIB_GENERIC0       15u
#define A830_IR3_VARYING_SLOT_POS           0u
#define A830_IR3_VARYING_SLOT_PSIZ          12u
#define A830_IR3_VARYING_SLOT_VAR0          32u
#define A830_IR3_FRAG_RESULT_DEPTH          0u
#define A830_IR3_FRAG_RESULT_STENCIL        1u
#define A830_IR3_FRAG_RESULT_COLOR          2u
#define A830_IR3_FRAG_RESULT_SAMPLE_MASK    3u
#define A830_IR3_FRAG_RESULT_DATA0          4u
#define A830_IR3_SYSVAL_VERTEX_ID           9u
#define A830_IR3_SYSVAL_INSTANCE_ID         10u
#define A830_IR3_SYSVAL_INSTANCE_INDEX      11u
#define A830_IR3_SYSVAL_VERTEX_ID_ZERO_BASE 12u
#define A830_IR3_SYSVAL_BASE_VERTEX         13u
#define A830_IR3_SYSVAL_FIRST_VERTEX        14u
#define A830_IR3_SYSVAL_BASE_INSTANCE       16u
#define A830_IR3_SYSVAL_FRAG_COORD                   19u
#define A830_IR3_SYSVAL_FRONT_FACE                   27u
#define A830_IR3_SYSVAL_SAMPLE_ID                    29u
#define A830_IR3_SYSVAL_SAMPLE_MASK_IN               32u
#define A830_IR3_SYSVAL_LOCAL_INVOCATION_ID 42u
#define A830_IR3_SYSVAL_LOCAL_INVOCATION_INDEX 43u
#define A830_IR3_SYSVAL_WORKGROUP_ID        47u
#define A830_IR3_SYSVAL_BARYCENTRIC_PERSP_PIXEL      59u
#define A830_IR3_SYSVAL_BARYCENTRIC_PERSP_SAMPLE     60u
#define A830_IR3_SYSVAL_BARYCENTRIC_PERSP_CENTROID   61u
#define A830_IR3_SYSVAL_BARYCENTRIC_PERSP_CENTER_RHW 62u
#define A830_IR3_SYSVAL_BARYCENTRIC_LINEAR_PIXEL     63u
#define A830_IR3_SYSVAL_BARYCENTRIC_LINEAR_CENTROID  64u
#define A830_IR3_SYSVAL_BARYCENTRIC_LINEAR_SAMPLE    65u
#define A830_IR3_SYSVAL_FRAG_SHADING_RATE            90u

/* Surface format mapping result for RB / SP / TPL1 / A2D programming */
typedef struct a830_format_info {
    enum a830_a6xx_format fmt;
    enum a830_a3xx_color_swap swap;
    enum a830_a6xx_2d_ifmt r2d_ifmt;
    enum a830_a6xx_sp_a2d_ifmt_type a2d_out_type;
    uint32_t bpp;
    bool is_srgb;
    bool is_float;
    bool is_depth;
} a830_format_info_t;

/* Embedded MIT AdrenoPM4 packet decoder plan */
typedef struct a830_pm4_packet_info {
    bool is_type7;
    uint32_t header;
    uint32_t reg_or_opcode;
    uint32_t payload_words;
    uint32_t total_words;
} a830_pm4_packet_info_t;

/* Odd-parity Type-4 / Type-7 header encoders and structural packet plan */
bool a830_pm4_type4_header(uint32_t reg, uint32_t count, uint32_t *out_header);
bool a830_pm4_type7_header(uint32_t opcode, uint32_t count, uint32_t *out_header);
bool a830_pm4_plan(const uint32_t *words, size_t word_count, a830_pm4_packet_info_t *out_info);

/* Clean MIT AdrenoPM4 compat aliases unless caller provides Kits/AdrenoPM4 */
#ifndef A830_PM4_NO_ADRENO_ALIASES
#ifndef ADRENO_PM4_H
typedef struct AdrenoPM4PacketInfo {
    bool is_type7;
    uint32_t header;
    uint32_t reg_or_opcode;
    uint32_t payload_words;
    uint32_t total_words;
} AdrenoPM4PacketInfo;

static inline bool AdrenoPM4Type4(uint32_t reg, uint32_t count, uint32_t *header) {
    return a830_pm4_type4_header(reg, count, header);
}

static inline bool AdrenoPM4Type7(uint32_t opcode, uint32_t count, uint32_t *header) {
    return a830_pm4_type7_header(opcode, count, header);
}

static inline bool AdrenoPM4Plan(const uint32_t *words, size_t word_count, AdrenoPM4PacketInfo *info) {
    a830_pm4_packet_info_t tmp;
    if (!a830_pm4_plan(words, word_count, &tmp)) {
        return false;
    }
    if (info) {
        info->is_type7 = tmp.is_type7;
        info->header = tmp.header;
        info->reg_or_opcode = tmp.reg_or_opcode;
        info->payload_words = tmp.payload_words;
        info->total_words = tmp.total_words;
    }
    return true;
}
#endif /* ADRENO_PM4_H */
#endif /* A830_PM4_NO_ADRENO_ALIASES */

/* Pixel format mapping helper */
a830_status_t a830_map_pixel_format(uint32_t pixel_format, a830_format_info_t *out_info);

/* fix14 §1A.2 ②: block-compressed geometry helper. Returns true for ASTC formats and reports the
 * texel block footprint + bytes per block; for every other format returns false with 1x1/0. */
bool a830_format_block_size(uint32_t pixel_format, uint32_t *out_block_w,
                                 uint32_t *out_block_h, uint32_t *out_bytes_per_block);

/* PM4 stream lifecycle & core packet emission */
a830_status_t a830_pm4_init(a830_pm4_stream_t *stream,
                            uint32_t *words,
                            uint32_t word_capacity,
                            const a830_bo_t *bo,
                            uint64_t iova);

a830_status_t a830_pm4_emit_pkt4(a830_pm4_stream_t *stream,
                                 uint32_t reg,
                                 const uint32_t *values,
                                 uint32_t count);

a830_status_t a830_pm4_emit_reg(a830_pm4_stream_t *stream,
                                uint32_t reg,
                                uint32_t value);

a830_status_t a830_pm4_emit_reg64(a830_pm4_stream_t *stream,
                                  uint32_t reg_lo,
                                  uint64_t value);

a830_status_t a830_pm4_emit_pkt7(a830_pm4_stream_t *stream,
                                 uint32_t opcode,
                                 const uint32_t *payload,
                                 uint32_t count);

a830_status_t a830_pm4_validate(const uint32_t *words,
                                uint32_t word_count,
                                uint32_t *out_packet_count);

/* A830 high-level GPU state & command encoders */
a830_status_t a830_pm4_emit_preamble_a830(a830_pm4_stream_t *stream,
                                          uint64_t border_color_iova,
                                          uint64_t tess_iova);

a830_status_t a830_pm4_emit_gmem_sysmem_barrier(a830_pm4_stream_t *stream,
                                                bool to_gmem,
                                                bool flush_color,
                                                bool flush_depth,
                                                bool flush_uche);

a830_status_t a830_pm4_emit_clear_2d(a830_pm4_stream_t *stream,
                                     const a830_surface_desc_t *surface,
                                     const a830_rect_t *rect,
                                     const float clear_color[4]);

a830_status_t a830_pm4_emit_render_pass_begin(a830_pm4_stream_t *stream,
                                              const a830_render_pass_desc_t *desc);

a830_status_t a830_pm4_emit_render_pass_end(a830_pm4_stream_t *stream,
                                            const a830_render_pass_desc_t *desc);

a830_status_t a830_pm4_emit_draw(a830_pm4_stream_t *stream,
                                 const a830_draw_desc_t *draw);
/* fix5 (AGX-VERDICT-fix5-carbon-spec §3/§5): internal cabi draw-state for
 * a830_pm4_emit_draw_with_cabi_state — staged user constants / UBOs / fb_fetch
 * textures emitted strictly after SP_UPDATE_CNTL + SP_*_CONFIG + shader load and
 * before CP_DRAW_*. Zero a830_contract.h / ABI change (SKIP_RUST=1 safe). */
typedef struct a830_pm4_cabi_const_span {
    uint32_t dst_vec4;
    uint32_t count_vec4;
    const uint32_t *dwords;
    uint64_t indirect_va; /* 0 = SS6_DIRECT via dwords; non-zero = SS6_INDIRECT from GPU VA */
} a830_pm4_cabi_const_span_t;

typedef struct a830_pm4_cabi_draw_state {
    const a830_pm4_cabi_const_span_t *vs_const_spans;
    uint32_t vs_const_span_count;
    uint32_t vs_const_max_vec4;
    const a830_pm4_cabi_const_span_t *fs_const_spans;
    uint32_t fs_const_span_count;
    uint32_t fs_const_max_vec4;
    uint16_t vs_ubo_mask;
    uint32_t vs_ubo_desc[16][2];
    uint16_t fs_ubo_mask;
    uint32_t fs_ubo_desc[16][2];
    uint32_t fb_fetch_ntex;
    uint32_t fb_fetch_tex_desc[8][16];
    /* fix7: SS6_INDIRECT + real 64B-aligned SP_PS_TEXMEMOBJ_BASE via backend ib2_patches */
    uint8_t  fb_fetch_use_indirect;
    uint64_t fb_fetch_indirect_iova; /* R1: non-zero emits final 64b VA directly (zero WC patch) */
    uint32_t *out_fb_base_patch_off;
    uint32_t *out_fb_load_patch_off;
    uint32_t *out_sc_cntl_patch_off; /* Optional: word offset of GRAS_SC_CNTL value dword for 1-pass fb_fetch */
    uint32_t ib1_draw_breadcrumb;
    /* fix6 (AGX-VERDICT-fix6-spec-review): full A830 3D linkage / MRT / VFD / PVT_MEM */
    uint8_t  has_cabi_linkage;
    uint8_t  has_cabi_mrt;
    uint8_t  has_cabi_vfd;
    uint8_t  has_cabi_pvtmem;
    /* VS -> VPC -> PS linkage (pre-packed per A830RenderPipelinePayload + LinkageExt + Ext2) */
    uint32_t vs_out_count;
    uint32_t sp_out_reg_count;
    uint32_t sp_vpc_dst_count;
    uint32_t vs_out_reg[16];
    uint32_t vs_vpc_dst[8];
    uint32_t vpc_stride;
    uint32_t pos_loc;
    uint32_t psize_loc;
    uint32_t num_nonpos_var;
    uint32_t clip_mask;
    uint32_t clip_dist_03_loc;
    uint32_t clip_dist_47_loc;
    uint32_t layer_loc;
    uint32_t viewport_loc;
    uint32_t primid_loc;
    uint32_t viewid_loc;
    uint32_t fill_mode;
    uint32_t vpc_interp_mode[8];
    uint32_t vpc_ps_repl_mode[8];
    uint32_t varmask[4];
    uint32_t ij_regid[7];
    uint32_t face_regid;
    uint32_t samp_id_regid;
    uint32_t smask_in_regid;
    uint32_t coord_xy_regid;
    uint32_t coord_zw_regid;
    uint32_t fragcoord_compmask;
    uint32_t ps_sysval_regs;
    uint32_t vfd_vertex_regid;
    uint32_t vfd_instance_regid;
    uint8_t  has_varmask;
    uint8_t  has_psize;
    uint8_t  raster_discard;
    uint8_t  depth_clip_neg1_to_1;
    /* MAPS-B5: dynamic GL clip state (A830_CMD_SET_DEPTH_BIAS APPLY_CLIP_MODE / viewport
     * flags), OR-ed over the PSO template per draw; a6xx_gras_cl_cntl bit positions. */
    uint8_t  vp_xform_disable;     /* GRAS_CL_CNTL.VP_XFORM_DISABLE (bit 8) */
    uint8_t  znear_clip_disable;   /* GRAS_CL_CNTL.ZNEAR_CLIP_DISABLE (bit 1) */
    uint8_t  zfar_clip_disable;    /* GRAS_CL_CNTL.ZFAR_CLIP_DISABLE (bit 2) */
    uint8_t  has_varyings;
    uint8_t  frag_face;
    uint8_t  sample_shading;
    uint8_t  post_depth_cov;
    uint8_t  need_pixlod;
    uint8_t  need_full_quad;
    uint8_t  force_late_z;
    uint8_t  prefetch_eoq;
    uint8_t  alpha_to_coverage;
    uint8_t  alpha_to_one;
    uint8_t  blend_dual_src;
    uint8_t  fs_dual_src_blend;
    /* Multi-MRT outputs (0..7) + depth/smask/stencilref + const output */
    uint32_t mrt_count;
    uint32_t frag_out_reg[8];
    uint32_t out_mask;
    uint32_t out_const_mask;
    uint32_t fs_depth_regid;
    uint32_t fs_smask_regid;
    uint32_t fs_stencilref_regid;
    /* VFD vertex buffer bindings & fetch/dest instructions */
    uint32_t vfd_binding_count;
    uint32_t vfd_attr_count;
    uint64_t vfd_vb_va[16];
    uint32_t vfd_vb_size[16];
    uint32_t vfd_vb_stride[16];
    uint32_t vfd_fetch_instr[16];
    uint32_t vfd_fetch_step_rate[16];
    uint32_t vfd_dest_cntl[16];
    /* VS/FS PVT_MEM scratch BOs from A830RenderPipelineExt2Payload */
    uint64_t vs_pvtmem_va;
    uint32_t vs_pvtmem_size_per_item;
    uint32_t vs_pvtmem_total_size;
    uint8_t  vs_pvtmem_per_wave;
    uint64_t fs_pvtmem_va;
    uint32_t fs_pvtmem_size_per_item;
    uint32_t fs_pvtmem_total_size;
    uint8_t  fs_pvtmem_per_wave;
    /* fix9 (4 Carbon Q2/Q3): pass-level MSAA sample count & GMEM mode for draw emission */
    uint8_t rp_sample_count;    /* 0 or 1 = 1x, 2/4 = MSAA */
    uint8_t rp_use_gmem;        /* 0 = SYSMEM, 1 = GMEM */
    uint8_t fs_uses_uav_store;  /* 1 = FS performs UAV/image store (forces SINGLE_PRIM_MODE=1) */
    uint8_t skip_pso_immutable; /* 1 = immutable VS/FS/VPC/PS/MRT regs already active (SDS or same PSO) */
    uint8_t skip_sp_config;     /* 1 = same PSO as previous draw in pass/IB2 (skip SP_UPDATE_CNTL + CONST_CONFIG) */
    /* Per-draw dirty-state mask (Turnip TU_CMD_DIRTY_* contract).
     * When use_dirty_mask == 0, all state blocks emit unconditionally (legacy direct callers). */
    uint8_t  use_dirty_mask;
    uint32_t dirty_mask;
    uint8_t *out_lrz_changed;   /* Optional: set to 1 if draw mutated lrz_valid/dir/write_disabled */
} a830_pm4_cabi_draw_state_t;

/* Per-draw fine-grained dirty bits shared by pm4_a830_cabi and RenderEncoder. */
#define A830_DRAW_DIRTY_PSO_SDS        (1u << 0)
#define A830_DRAW_DIRTY_SP_CONFIG      (1u << 1)
#define A830_DRAW_DIRTY_VIEWPORT       (1u << 2)
#define A830_DRAW_DIRTY_SCISSOR        (1u << 3)
#define A830_DRAW_DIRTY_RAST           (1u << 4)
#define A830_DRAW_DIRTY_MSAA           (1u << 5)
#define A830_DRAW_DIRTY_BLEND          (1u << 6)
#define A830_DRAW_DIRTY_BLEND_CONST    (1u << 7)
#define A830_DRAW_DIRTY_DEPTH_STENCIL  (1u << 8)
#define A830_DRAW_DIRTY_STENCIL_REF    (1u << 9)
#define A830_DRAW_DIRTY_LRZ_VRS        (1u << 10)
#define A830_DRAW_DIRTY_PRIM_RESTART   (1u << 11)
#define A830_DRAW_DIRTY_VFD            (1u << 12)
#define A830_DRAW_DIRTY_ALL            0xFFFFFFFFu

/* Orthogonal zero-bloat direct draw PODs (Stage 3.5a). */
#define A830_MAX_VFD_BINDINGS 16u

typedef struct a830_vfd_state {
    uint32_t binding_count;
    uint32_t attr_count;
    uint64_t vb_va[A830_MAX_VFD_BINDINGS];
    uint32_t vb_size[A830_MAX_VFD_BINDINGS];
    uint32_t vb_stride[A830_MAX_VFD_BINDINGS];
    uint32_t fetch_instr[A830_MAX_VFD_BINDINGS];
    uint32_t fetch_step_rate[A830_MAX_VFD_BINDINGS];
    uint32_t dest_cntl[A830_MAX_VFD_BINDINGS];
} a830_vfd_state_t;

typedef struct a830_stencil_face_compact {
    uint8_t compare_func;
    uint8_t stencil_fail_op;
    uint8_t depth_fail_op;
    uint8_t depth_stencil_pass_op;
    uint8_t read_mask;
    uint8_t write_mask;
} a830_stencil_face_compact_t;

typedef struct a830_depth_stencil_compact {
    uint8_t depth_test_enable;
    uint8_t depth_write_enable;
    uint8_t depth_compare_func;
    uint8_t stencil_test_enable;
    a830_stencil_face_compact_t front;
    a830_stencil_face_compact_t back;
} a830_depth_stencil_compact_t;

typedef struct a830_color_blend_compact {
    uint8_t blend_enable;
    uint8_t rgb_op;
    uint8_t alpha_op;
    uint8_t src_rgb;
    uint8_t dst_rgb;
    uint8_t src_alpha;
    uint8_t dst_alpha;
    uint8_t write_mask;
} a830_color_blend_compact_t;

/* Read-only immutable PSO draw template (no dead 512B fb_fetch_tex_desc or 448B vfd_*). */
typedef struct a830_pso_draw_template {
    const a830_pm4_cabi_const_span_t *vs_const_spans;
    uint32_t vs_const_span_count;
    uint32_t vs_const_max_vec4;
    const a830_pm4_cabi_const_span_t *fs_const_spans;
    uint32_t fs_const_span_count;
    uint32_t fs_const_max_vec4;
    uint32_t vs_ubo_desc[16][2];
    uint32_t fs_ubo_desc[16][2];
    uint16_t vs_ubo_mask;
    uint16_t fs_ubo_mask;
    uint32_t fb_fetch_ntex;
    uint8_t  fb_fetch_use_indirect;
    uint8_t  has_cabi_linkage;
    uint8_t  has_cabi_mrt;
    uint8_t  has_cabi_pvtmem;
    uint32_t vs_out_count;
    uint32_t sp_out_reg_count;
    uint32_t sp_vpc_dst_count;
    uint32_t vs_out_reg[16];
    uint32_t vs_vpc_dst[8];
    uint32_t vpc_stride;
    uint32_t pos_loc;
    uint32_t psize_loc;
    uint32_t num_nonpos_var;
    uint32_t clip_mask;
    uint32_t clip_dist_03_loc;
    uint32_t clip_dist_47_loc;
    uint32_t layer_loc;
    uint32_t viewport_loc;
    uint32_t primid_loc;
    uint32_t viewid_loc;
    uint32_t fill_mode;
    uint32_t vpc_interp_mode[8];
    uint32_t vpc_ps_repl_mode[8];
    uint32_t varmask[4];
    uint32_t ij_regid[7];
    uint32_t face_regid;
    uint32_t samp_id_regid;
    uint32_t smask_in_regid;
    uint32_t coord_xy_regid;
    uint32_t coord_zw_regid;
    uint32_t fragcoord_compmask;
    uint32_t ps_sysval_regs;
    uint32_t vfd_vertex_regid;
    uint32_t vfd_instance_regid;
    uint32_t mrt_count;
    uint32_t frag_out_reg[8];
    uint32_t out_mask;
    uint32_t out_const_mask;
    uint32_t fs_depth_regid;
    uint32_t fs_smask_regid;
    uint32_t fs_stencilref_regid;
    uint64_t vs_pvtmem_va;
    uint64_t fs_pvtmem_va;
    uint32_t vs_pvtmem_size_per_item;
    uint32_t vs_pvtmem_total_size;
    uint32_t fs_pvtmem_size_per_item;
    uint32_t fs_pvtmem_total_size;
    uint8_t  has_varmask;
    uint8_t  has_psize;
    uint8_t  raster_discard;
    uint8_t  depth_clip_neg1_to_1;
    uint8_t  has_varyings;
    uint8_t  frag_face;
    uint8_t  sample_shading;
    uint8_t  post_depth_cov;
    uint8_t  need_pixlod;
    uint8_t  need_full_quad;
    uint8_t  force_late_z;
    uint8_t  prefetch_eoq;
    uint8_t  alpha_to_coverage;
    uint8_t  alpha_to_one;
    uint8_t  blend_dual_src;
    uint8_t  fs_dual_src_blend;
    uint8_t  vs_pvtmem_per_wave;
    uint8_t  fs_pvtmem_per_wave;
    uint8_t  fs_uses_uav_store;
    uint8_t  fs_prefetch_count;
    uint8_t  reserved_flags[4];
    a830_fs_prefetch_cmd_t fs_prefetch[A830_MAX_SAMPLER_PREFETCH];
} a830_pso_draw_template_t;

/* Compact bindless-only 3D draw descriptor (<= 512 B, drops 4224 B dead arrays). */
typedef struct a830_draw_fast {
    a830_viewport_t viewport;
    uint64_t index_offset;
    const a830_bo_t *index_bo;
    const a830_ir3_shader_t *vs;
    const a830_ir3_shader_t *fs;
    uint64_t vs_iova;
    uint64_t fs_iova;
    uint64_t indirect_iova;
    uint64_t indirect_offset;
    uint64_t visibility_iova;
    uint64_t visibility_offset;
    a830_rect_t scissor;
    a830_color_blend_compact_t color_blend[A830_MAX_COLOR_RTS];
    a830_depth_stencil_compact_t depth_stencil;
    float blend_color[4];
    uint32_t vertex_start;
    uint32_t vertex_count;
    uint32_t instance_count;
    uint32_t base_instance;
    int32_t  base_vertex;
    uint32_t stencil_ref_front;
    uint32_t stencil_ref_back;
    uint32_t color_blend_mask;
    uint32_t draw_flags;
    float depth_bias;
    float depth_bias_slope_scale;
    float depth_bias_clamp;
    uint32_t memory_barrier_mask;
    uint32_t visibility_mode;
    uint32_t guardband_horz;
    uint32_t guardband_vert;
    uint32_t prim_restart_custom_index;
    uint32_t indirect_draw_count;
    uint32_t indirect_stride;
    uint8_t  primitive_type;
    uint8_t  indexed;
    uint8_t  index_type;
    uint8_t  cull_mode;
    uint8_t  winding;
    uint8_t  is_indirect;
    uint8_t  has_explicit_guardband;
    uint8_t  prim_restart_explicit;
    uint8_t  prim_restart_enable;
    uint8_t  prim_restart_has_custom;
    uint8_t  reserved[2];
} a830_draw_fast_t;

/* Per-draw dynamic scalars and borrowed VFD/patch pointers (<= 128 B). */
typedef struct a830_draw_dyn_state {
    uint64_t fb_fetch_indirect_iova;   /* Non-zero emits final 64b VA directly (0 WC patch) */
    const a830_vfd_state_t *vfd;       /* Borrowed live VFD state (0 memcpy) */
    uint8_t  *out_lrz_changed;         /* Optional: set to 1 if draw mutated LRZ state */
    uint32_t *out_sc_cntl_patch_off;   /* Optional: word offset of GRAS_SC_CNTL value dword */
    uint32_t *out_fb_base_patch_off;   /* Optional: legacy placeholder patch offset */
    uint32_t *out_fb_load_patch_off;   /* Optional: legacy placeholder patch offset */
    const uint32_t *fb_fetch_tex_desc_direct; /* Optional: legacy non-indirect descriptor array */
    uint32_t dirty_mask;
    uint32_t ib1_draw_breadcrumb;
    uint8_t  use_dirty_mask;
    uint8_t  rp_sample_count;
    uint8_t  rp_use_gmem;
    uint8_t  vp_xform_disable;
    uint8_t  znear_clip_disable;
    uint8_t  zfar_clip_disable;
    uint8_t  skip_pso_immutable;
    uint8_t  skip_sp_config;
    uint8_t  emit_fb_fetch_indirect;   /* 0 = skip repeated 12-dw indirect, 1 = emit */
    uint8_t  reserved[7];
} a830_draw_dyn_state_t;

#ifdef __cplusplus
static_assert(sizeof(a830_draw_fast_t) <= 512, "a830_draw_fast_t must be <= 512 bytes");
static_assert(sizeof(a830_draw_dyn_state_t) <= 128, "a830_draw_dyn_state_t must be <= 128 bytes");
static_assert(sizeof(a830_pso_draw_template_t) <= 1024, "a830_pso_draw_template_t must be <= 1024 bytes");
#else
_Static_assert(sizeof(a830_draw_fast_t) <= 512, "a830_draw_fast_t must be <= 512 bytes");
_Static_assert(sizeof(a830_draw_dyn_state_t) <= 128, "a830_draw_dyn_state_t must be <= 128 bytes");
_Static_assert(sizeof(a830_pso_draw_template_t) <= 1024, "a830_pso_draw_template_t must be <= 1024 bytes");
#endif

a830_status_t a830_pm4_emit_draw_direct(a830_pm4_stream_t *stream,
                                        const a830_draw_fast_t *draw,
                                        const a830_pso_draw_template_t *pso,
                                        const a830_draw_dyn_state_t *dyn);

a830_status_t a830_pm4_emit_draw_with_cabi_state(a830_pm4_stream_t *stream,
                                                 const a830_draw_desc_t *draw,
                                                 const a830_pm4_cabi_draw_state_t *cabi);

/* Phase 9.2: Emit the exact immutable PSO register block (SP VS/FS shaders + PVT_MEM +
 * VPC/SP/PC/GRAS/RB linkage & MRT output mapping, strictly excluding SP_UPDATE_CNTL and
 * SP_*_CONST_CONFIG) for pre-baking into CP_SET_DRAW_STATE group 0. */
a830_status_t a830_pm4_emit_pso_immutable_direct(a830_pm4_stream_t *stream,
                                                 const a830_ir3_shader_t *vs,
                                                 const a830_ir3_shader_t *fs,
                                                 uint64_t vs_iova,
                                                 uint64_t fs_iova,
                                                 const a830_pso_draw_template_t *pso);
a830_status_t a830_pm4_emit_pso_immutable_a830(a830_pm4_stream_t *stream,
                                               const a830_ir3_shader_t *vs,
                                               const a830_ir3_shader_t *fs,
                                               uint64_t vs_iova,
                                               uint64_t fs_iova,
                                               const a830_pm4_cabi_draw_state_t *cabi);

/* fix5 thin wrapper: build the fb_fetch texture descriptor for render-pass RT rt_idx
 * (looks up rt_info[A830_MAX_COLOR_RTS] + eff_samples internally, then calls
 * a830_pm4_build_fbfetch_tex_desc). Lets checkpoint-2 pm4_a830_cabi.cpp call it
 * without exposing the internal format-lookup details. Zero a830_contract.h change. */
a830_status_t a830_pm4_build_fbfetch_tex_desc_for_rp(const a830_gmem_plan_t *plan,
                                                     const a830_render_pass_desc_t *desc,
                                                     uint32_t rt_idx,
                                                     uint32_t out_dw[16]);

a830_status_t a830_pm4_emit_blit_2d(a830_pm4_stream_t *stream,
                                    const a830_blit_desc_t *blit);

a830_status_t a830_pm4_pack_tex_desc_a830(const a830_surface_desc_t *surf,
                                           uint32_t out_dw[A830_TEX_DESC_DWORDS]);

a830_status_t a830_pm4_pack_samp_desc_a830(const a830_sampler_desc_t *samp,
                                            uint32_t out_dw[A830_SAMP_DESC_DWORDS]);

typedef enum a830_a6xx_rotation {
    A830_A2D_ROTATE_0     = 0u,
    A830_A2D_ROTATE_90    = 1u,
    A830_A2D_ROTATE_180   = 2u,
    A830_A2D_ROTATE_270   = 3u,
    A830_A2D_ROTATE_HFLIP = 4u,
    A830_A2D_ROTATE_VFLIP = 5u,
} a830_a6xx_rotation_t;

a830_status_t a830_pm4_emit_blit_2d_surfaces_rot(a830_pm4_stream_t *stream,
                                                 const a830_surface_desc_t *src,
                                                 const a830_rect_t *src_rect,
                                                 const a830_surface_desc_t *dst,
                                                 const a830_rect_t *dst_rect,
                                                 bool linear_filter,
                                                 bool emit_post_sync,
                                                 a830_a6xx_rotation_t rotate);

a830_status_t a830_pm4_emit_blit_2d_surfaces_ex(a830_pm4_stream_t *stream,
                                                const a830_surface_desc_t *src,
                                                const a830_rect_t *src_rect,
                                                const a830_surface_desc_t *dst,
                                                const a830_rect_t *dst_rect,
                                                bool linear_filter,
                                                bool emit_post_sync);

a830_status_t a830_pm4_emit_blit_2d_surfaces(a830_pm4_stream_t *stream,
                                             const a830_surface_desc_t *src,
                                             const a830_rect_t *src_rect,
                                             const a830_surface_desc_t *dst,
                                             const a830_rect_t *dst_rect,
                                             bool linear_filter);

/* M3 GMEM binning planner & planned render-pass / per-tile emission.
 * active_bin_x0..x1 / y0..y1 are half-open bin indices [x0, x1) x [y0, y1).
 * Usable GMEM attachment budget is capped at A830_GMEM_DEPTH_CCU_OFFSET (0x9CC000).
 * Sysmem fallback reasons: 0 = GMEM active, 1 = GMEM not requested, 2 = exceeds usable GMEM. */
a830_status_t a830_pm4_plan_gmem_pass(const a830_render_pass_desc_t *desc,
                                      a830_gmem_plan_t *out_plan);

/* Stage C-C3 2a (AGX-RULING-StageC-C3-MEMOBJ.md §1): GMEM fb-fetch bindless
 * texture descriptor (A8XX_TEX_MEMOBJ_0..7 + desc[8..15]=0) + descriptor-table
 * build (63 slots * 64B = 4032B, fb-read slot 55+rt at (55+rt)*64) +
 * SP_GFX_BINDLESS_BASE(4)=0xAB12 / SP_GFX_BINDLESS_INVALIDATE=0xAB08 emission.
 * A8XX TILE6_2: base_addr = color_gmem_offset (gmem_base_iova NOT added). */
void a830_pm4_build_fbfetch_tex_desc(const a830_gmem_plan_t *plan,
                                     const a830_render_pass_desc_t *desc,
                                     const a830_format_info_t *rt_info,
                                     uint32_t eff_samples, uint32_t rt_idx,
                                     uint32_t out_dw[16]);
a830_status_t a830_pm4_build_fbfetch_desc_table(const a830_gmem_plan_t *plan,
                                                const a830_render_pass_desc_t *desc,
                                                const a830_format_info_t *rt_info,
                                                uint32_t eff_samples,
                                                uint32_t out_table_dwords[1008u]);
a830_status_t a830_pm4_emit_fbfetch_bindless(a830_pm4_stream_t *stream,
                                             uint64_t desc_bo_iova);

a830_status_t a830_pm4_emit_render_pass_begin_planned(a830_pm4_stream_t *stream,
                                                      const a830_render_pass_desc_t *desc,
                                                      const a830_gmem_plan_t *plan);

a830_status_t a830_pm4_emit_render_pass_end_planned(a830_pm4_stream_t *stream,
                                                    const a830_render_pass_desc_t *desc,
                                                    const a830_gmem_plan_t *plan);

a830_status_t a830_pm4_emit_gmem_tile_begin(a830_pm4_stream_t *stream,
                                            const a830_render_pass_desc_t *desc,
                                            const a830_gmem_plan_t *plan,
                                            uint32_t tile_x,
                                            uint32_t tile_y);

a830_status_t a830_pm4_emit_gmem_tile_end(a830_pm4_stream_t *stream,
                                          const a830_render_pass_desc_t *desc,
                                          const a830_gmem_plan_t *plan,
                                          uint32_t tile_x,
                                          uint32_t tile_y);

a830_status_t a830_pm4_emit_gmem_pass_begin(a830_pm4_stream_t *stream,
                                            const a830_render_pass_desc_t *desc,
                                            const a830_gmem_plan_t *plan);

a830_status_t a830_pm4_emit_gmem_tile_begin_fast(a830_pm4_stream_t *stream,
                                                 const a830_render_pass_desc_t *desc,
                                                 const a830_gmem_plan_t *plan,
                                                 uint32_t tile_x,
                                                 uint32_t tile_y);

a830_status_t a830_pm4_emit_gmem_tile_end_fast(a830_pm4_stream_t *stream,
                                               const a830_render_pass_desc_t *desc,
                                               const a830_gmem_plan_t *plan,
                                               uint32_t tile_x,
                                               uint32_t tile_y);

a830_status_t a830_pm4_emit_gmem_pass_end(a830_pm4_stream_t *stream,
                                          const a830_render_pass_desc_t *desc,
                                          const a830_gmem_plan_t *plan);

a830_status_t a830_pm4_emit_compute_dispatch(a830_pm4_stream_t *stream,
                                             const a830_compute_dispatch_desc_t *disp);

/* Stage B.3: Lightweight Adreno 830 SYSMEM RB->TPL1 / fb-fetch barrier that cleans
 * CCU color/depth + optionally cleans/invalidates UCHE WITHOUT invalidating CCU
 * (keeping the 3 MiB CCU hot) and WITHOUT redundant GMEM/VPC carveout register reloads. */
a830_status_t a830_pm4_emit_rb_to_tpl1_barrier(a830_pm4_stream_t *stream,
                                               bool clean_color,
                                               bool clean_depth,
                                               bool clean_uche,
                                               bool inv_uche);

/* Internal deferred-SYSMEM depth-write tracking (stream->flags bit 31, not an ABI field). */
#define A830_STREAM_INTERNAL_DEFER_DEPTH (1u << 31u)

/* Mesa 26.3.3 tu_cmd_buffer.cc:411-425: settle outstanding SYSMEM CCU depth writes via
 * CCU_CLEAN_DEPTH -> CCU_INVALIDATE_DEPTH -> WFI before A2D D/S clear overwrites CCU lines. */
a830_status_t a830_pm4_emit_ccu_depth_pre_clear_sync(a830_pm4_stream_t *stream);

/* Gen8 A830 draw-between fb_fetch barrier:
 * - GMEM: native A8XX DEBUG_LABEL + SUBPASS_SLICE_FENCE (0x36) + DEBUG_LABEL
 *   (Mesa 26.3.3 tu_cmd_buffer.cc:441-496 — per-slice RB->FS sync + UCHE GMEM
 *   aperture invalidate, zero full UCHE inv and zero full-GPU WFI).
 * - SYSMEM: CCU_FLUSH_COLOR + CACHE_CLEAN + CACHE_INVALIDATE7 + CP_WAIT_FOR_IDLE. */
a830_status_t a830_pm4_emit_fb_fetch_barrier(a830_pm4_stream_t *stream,
                                             bool use_gmem);

/* Stage B.3: Top-level IB1 segment-end CCU + UCHE clean (Turnip vkEndCommandBuffer
 * parity; prevents next segment's CCU_INVALIDATE_COLOR/DEPTH preamble from discarding
 * out-of-pass A2D blit or SYSMEM render writes). */
a830_status_t a830_pm4_emit_segment_end_clean(a830_pm4_stream_t *stream,
                                              bool clean_ccu_color,
                                              bool clean_ccu_depth,
                                              bool clean_uche);

/* Gen8 A830 HW-binning helpers (single source of truth for PVT_MEM & binning regs). */
void a830_pm4_encode_cabi_pvtmem(uint64_t va, uint32_t per_item,
                                 uint32_t total_sp, uint8_t per_wave,
                                 uint32_t *out_param, uint64_t *out_base,
                                 uint32_t *out_sz, uint32_t *out_stack);
a830_status_t a830_pm4_emit_bin_size_window_binning(a830_pm4_stream_t *stream,
                                                    uint32_t render_w,
                                                    uint32_t render_h,
                                                    uint32_t bin_w,
                                                    uint32_t bin_h);

/* B6-3a five-state barrier coalescing (Gen8 A830v2 locked to B3+B4 mode).
 * Five-state barrier tracking lives in a830_pm4_stream_t::barrier_state. */
bool a830_pm4_barrier_rb_to_tpl1_satisfied(const a830_pm4_stream_t *stream);
bool a830_pm4_barrier_pass_begin_satisfied(const a830_pm4_stream_t *stream,
                                           bool use_gmem);

#ifdef __cplusplus
}
#endif

#endif /* A830_PM4_A830_H */
