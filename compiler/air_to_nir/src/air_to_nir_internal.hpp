// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "air_to_nir/air_to_nir.hpp"

#ifdef A830_AIR_HAS_MESA
/* Match Mesa 85fda3b36405 release build ABI exactly (prevent PACKED/ENUM_PACKED struct drift!). */
#ifndef HAVE_FUNC_ATTRIBUTE_PACKED
#define HAVE_FUNC_ATTRIBUTE_PACKED 1
#endif
#ifndef MESA_DEBUG
#define MESA_DEBUG 0
#endif
#ifndef UTIL_ARCH_LITTLE_ENDIAN
#define UTIL_ARCH_LITTLE_ENDIAN 1
#endif
#ifndef UTIL_ARCH_BIG_ENDIAN
#define UTIL_ARCH_BIG_ENDIAN 0
#endif
#ifndef HAVE_PTHREAD
#define HAVE_PTHREAD 1
#endif
#ifndef HAVE_TIMESPEC_GET
#define HAVE_TIMESPEC_GET 1
#endif
#ifndef HAVE_STRUCT_TIMESPEC
#define HAVE_STRUCT_TIMESPEC 1
#endif
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "freedreno/common/freedreno_dev_info.h"
#include "freedreno/ir3/ir3_compiler.h"
#include "freedreno/ir3/ir3_nir.h"
#include "freedreno/ir3/ir3_shader.h"
#include "util/ralloc.h"
static_assert(sizeof(nir_instr_type) == 1, "ENUM_PACKED mismatch with Mesa libnir.a!");

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#endif

namespace a830::air {

#ifdef A830_AIR_HAS_MESA
struct NirBuildOutput {
    A830AirStatus status = A830_AIR_OK;
    std::string error_detail;
    nir_shader *nir = nullptr;
    LoweredReflectionMeta meta;
};

NirBuildOutput lower_air_to_nir(struct ir3_compiler *compiler,
                                const AirModule &mod,
                                const AirEntryPointMeta &entry,
                                const LoweringOptions &opts);

#pragma GCC visibility push(hidden)

enum class PtrKind : uint8_t {
    Invalid,
    DeviceBuffer,
    ConstantBuffer,
    ThreadgroupBuffer,
    Texture,
    Sampler,
    InlineSampler,
    ArgumentBuffer,
    VisibleFuncTable,
    VisibleFuncPtr,
    FunctionRef,
    LocalAlloca,
    FuncConstGlobal,
    ConstGlobalData,
    Selected,
    PredicatedOff,
    GlobalAddr, // 64-bit GPU virtual address or Tier-2 bindless gpuResourceID loaded from memory
    BufferArray, // Metal array<device T*, N> / array_ref<T> [[buffer(loc)]] spanning loc..loc+N-1
    Imageblock, // Explicit compute imageblock<T, layout_explicit> backed by SLM
};

static inline const char *ptr_kind_name(PtrKind k) {
    switch (k) {
        case PtrKind::Invalid: return "Invalid";
        case PtrKind::DeviceBuffer: return "DeviceBuffer";
        case PtrKind::ConstantBuffer: return "ConstantBuffer";
        case PtrKind::ThreadgroupBuffer: return "ThreadgroupBuffer";
        case PtrKind::Texture: return "Texture";
        case PtrKind::Sampler: return "Sampler";
        case PtrKind::InlineSampler: return "InlineSampler";
        case PtrKind::ArgumentBuffer: return "ArgumentBuffer";
        case PtrKind::VisibleFuncTable: return "VisibleFuncTable";
        case PtrKind::VisibleFuncPtr: return "VisibleFuncPtr";
        case PtrKind::FunctionRef: return "FunctionRef";
        case PtrKind::LocalAlloca: return "LocalAlloca";
        case PtrKind::FuncConstGlobal: return "FuncConstGlobal";
        case PtrKind::ConstGlobalData: return "ConstGlobalData";
        case PtrKind::Selected: return "Selected";
        case PtrKind::PredicatedOff: return "PredicatedOff";
        case PtrKind::GlobalAddr: return "GlobalAddr";
        case PtrKind::BufferArray: return "BufferArray";
        case PtrKind::Imageblock: return "Imageblock";
    }
    return "Unknown";
}

struct PointerRef {
    PtrKind kind = PtrKind::Invalid;
    uint32_t metal_index = 0;
    uint32_t desc_slot = 0;
    uint32_t array_length = 1;
    uint32_t buffer_size = 0;
    uint32_t pointee_tid = 0;
    uint32_t tex_dim = 2;
    bool tex_array = false;
    bool tex_depth = false;
    bool is_resource_array_ptr = false;
    uint32_t access = 1;
    uint32_t address_space = 1; // Metal address space of the buffer (1 = device, 2 = constant)
    uint32_t fc_index = 0;
    uint32_t shared_base = 0;
    nir_def *dyn_shared_base = nullptr;
    nir_variable *local_var = nullptr;
    uint32_t local_elem_tid = 0;
    uint32_t local_elem_stride = 4;
    bool local_is_typed_array = false;
    bool local_is_scalar_or_vec = false;
    bool is_null_tex = false;
    bool is_null_or_dead_const = false;
    nir_def *null_tex_cond = nullptr; // optional i1: true when texture is null
    nir_def *sel_cond = nullptr;      // i1 condition for PtrKind::Selected
    std::shared_ptr<PointerRef> sel_true;
    std::shared_ptr<PointerRef> sel_false;
    std::shared_ptr<std::vector<AirArgBufField>> argbuf_fields;
    std::string argbuf_name;
    uint32_t vft_location = 0;
    nir_def *vft_index = nullptr;
    const AirModule *fn_ref_mod = nullptr;
    const AirFunction *fn_ref = nullptr;
    nir_def *byte_offset = nullptr; // 32-bit byte offset from base
    nir_def *global_va = nullptr;   // 64-bit GPU VA / gpuResourceID for PtrKind::GlobalAddr
    bool is_constant_space = false; // Metal addrspace(2) immutable constant buffer pointer
};

static inline uint64_t mask_for_bits(unsigned bs) {
    if (bs >= 64u) return ~uint64_t(0);
    if (bs == 0u) return 0u;
    return (uint64_t(1) << bs) - 1u;
}

static inline int64_t sext_bits(uint64_t v, unsigned bs) {
    v &= mask_for_bits(bs);
    if (bs == 0u || bs >= 64u) return static_cast<int64_t>(v);
    const uint64_t sign_bit = uint64_t(1) << (bs - 1u);
    if (v & sign_bit) v |= ~mask_for_bits(bs);
    return static_cast<int64_t>(v);
}

bool eval_const_u64(nir_def *d, uint64_t &out, unsigned chan = 0, int depth = 0);

static inline bool eval_const_bool(nir_def *d, bool &out, int depth = 0) {
    uint64_t v = 0;
    if (!eval_const_u64(d, v, 0, depth)) return false;
    out = (v != 0);
    return true;
}

struct AirVal {
    bool is_ptr = false;
    bool is_agg = false;
    uint32_t type_id = 0;
    nir_def *ssa = nullptr;
    PointerRef ptr;
    std::vector<AirVal> agg;
};

static inline bool starts_with(const std::string &s, const char *prefix) {
    return s.rfind(prefix, 0) == 0;
}

static inline bool contains(const std::string &s, const char *sub) {
    return s.find(sub) != std::string::npos;
}

static inline enum glsl_sampler_dim tex_dim_to_glsl(uint32_t d) {
    switch (d) {
        case 1: return GLSL_SAMPLER_DIM_1D;
        case 2: return GLSL_SAMPLER_DIM_2D;
        case 3: return GLSL_SAMPLER_DIM_3D;
        case 4: return GLSL_SAMPLER_DIM_CUBE;
        case 5: return GLSL_SAMPLER_DIM_BUF;
        case 6: return GLSL_SAMPLER_DIM_MS;
        default: return GLSL_SAMPLER_DIM_2D;
    }
}

static inline uint32_t tex_coord_comps(uint32_t d, bool is_array) {
    uint32_t base = 2;
    switch (d) {
        case 1: case 5: base = 1; break;
        case 2: case 6: base = 2; break;
        case 3: case 4: base = 3; break;
        default: base = 2; break;
    }
    return base + (is_array ? 1u : 0u);
}

static inline float fp16_bits_to_float32(uint16_t h) {
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    const uint32_t exp = (h >> 10) & 0x1Fu;
    const uint32_t mant = h & 0x3FFu;
    uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            float v = std::ldexp(static_cast<float>(mant), -24);
            if (sign) v = -v;
            return v;
        }
    } else if (exp == 31) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, 4);
    return out;
}

bool parse_user_locn_tag(const std::string &tag, uint32_t &out_locn);

static inline std::string strip_vis_suffix(std::string s) {
    static constexpr char kVis[] = ".MTL_VISIBLE_FN_REF";
    static constexpr size_t kVisLen = sizeof(kVis) - 1u;
    if (s.size() > kVisLen && s.compare(s.size() - kVisLen, kVisLen, kVis) == 0) {
        s.resize(s.size() - kVisLen);
    }
    return s;
}

bool ptr_same_storage_base(const PointerRef &a, const PointerRef &b);

bool collect_ptr_active_bases(const PointerRef &p,
                                     std::vector<PointerRef> &out,
                                     size_t max_bases = 64u,
                                     int depth = 0);

class AirToNirLowerer {
public:
    AirToNirLowerer(struct ir3_compiler *compiler,
                    const AirModule &mod,
                    const AirEntryPointMeta &entry,
                    const LoweringOptions &opts);

    NirBuildOutput run();

private:
    struct ir3_compiler *compiler_;
    const AirModule *cur_mod_;
    const AirEntryPointMeta &entry_;
    const LoweringOptions &opts_;
    const std::unordered_map<uint32_t, FuncConstBinding> *cur_func_constants_ = nullptr;
    bool uses_buffer_va_table_ = false;
    bool has_imageblock_ = false;
    uint32_t imgblk_data_size_ = 0u;
    int32_t mip_write_tex_index_ = -1;
    std::vector<nir_load_const_instr *> dyn_tg_base_lcs_;
    nir_builder b_{};
    LoweredReflectionMeta meta_;
    A830AirStatus status_ = A830_AIR_OK;
    std::string err_;
    uint32_t next_temp_id_ = 0;
    uint32_t inline_depth_ = 0;
    uint32_t dynamic_cf_depth_ = 0;
    bool in_static_init_ = false;
    bool func_uses_sgm_ = false;
    struct LocalPtrSlot {
        nir_variable *base_id_var = nullptr;
        nir_variable *offset_var = nullptr;
        nir_variable *null_var = nullptr;
        bool has_null_state = false;
        std::vector<PointerRef> bases;
    };

    std::map<std::pair<const AirModule *, uint32_t>, PointerRef> const_global_ptrs_;
    std::map<std::pair<uint64_t, uint64_t>, uint32_t> inline_sampler_slot_by_raw_;
    std::unordered_map<const nir_variable *, std::vector<uint32_t>> const_global_shadow_;
    std::unordered_map<const nir_variable *, std::unordered_map<uint64_t, LocalPtrSlot>> local_alloca_ptrs_;
    std::unordered_map<const nir_variable *, std::vector<uint64_t>> local_alloca_ptr_offsets_;
    std::unordered_set<const AirModule *> initialized_mods_;
    std::unordered_set<uint64_t> recorded_bindings_;

    bool ptr_base_matches_result_ptr_type(const PointerRef &base, uint32_t res_ptr_tid) const;

    static bool can_scalar_load_from_ptr(const PointerRef &p, int depth = 0);
    bool unwrap_resource_array_type(uint32_t tid,
                                    uint32_t &out_count,
                                    uint32_t &out_elem_tid,
                                    bool &out_wrapped_struct) const;

    PointerRef make_resource_array_elem(const PointerRef &arr_ptr,
                                        uint32_t elem_idx,
                                        uint32_t pointee_tid,
                                        bool emit_zero_off = true);

    PointerRef resolve_resource_array_ptr_load(const PointerRef &arr_ptr, nir_def *off, uint32_t pointee_tid);

    void collect_type_ptr_offsets(uint32_t tid,
                                  uint64_t base_off,
                                  std::vector<uint64_t> &out,
                                  uint32_t depth = 0) const;

    PointerRef combine_selected_ptrs(nir_def *cond,
                                     const PointerRef &t,
                                     const PointerRef &f,
                                     uint32_t ptid);

    PointerRef load_local_ptr_slot(const LocalPtrSlot &lps, uint32_t ptid);

    bool store_local_ptr_slot(LocalPtrSlot &lps, const PointerRef &p, nir_def *cond);

    nir_def *eval_ptr_null_flag_rec(const PointerRef &p);

    bool resolve_ptr_base_id_rec(const PointerRef &p,
                                 const std::vector<PointerRef> &bases,
                                 nir_def *&out_id);

    PointerRef build_selected_ptr_tree_rec(const std::vector<PointerRef> &bases,
                                           size_t lo, size_t hi,
                                           nir_def *bid,
                                           nir_def *bo,
                                           uint32_t pointee_tid);

    bool eval_static_global_u32(uint32_t gvid, uint32_t &out_val) const;

    bool fail(A830AirStatus st, const std::string &msg) {
        if (status_ == A830_AIR_OK) {
            status_ = st;
            err_ = msg;
        }
        return false;
    }

    nir_def *threadgroup_offset(const PointerRef &ptr, nir_def *off);

    bool finalize_dynamic_threadgroup_layout();

    bool type_uses_bfloat_rec(uint32_t tid, std::unordered_set<uint32_t> &vis, int depth) const;

    bool type_uses_bfloat(uint32_t tid) const;

    static bool bf16_lowering_enabled();

    bool is_bf16_type(uint32_t tid) const {
        if (tid >= cur_mod_->types.size()) return false;
        const AirType &t = cur_mod_->types[tid];
        if (t.kind == TypeKind::Vector) return is_bf16_type(t.elem_type);
        return t.kind == TypeKind::BFloat16;
    }

    nir_def *bf16_to_f32(nir_def *v16) {
        nir_def *u = (v16->bit_size == 32) ? v16 : nir_u2u32(&b_, v16);
        return nir_ishl_imm(&b_, u, 16);
    }

    nir_def *f32_to_bf16(nir_def *f32) {
        nir_def *v = (f32->bit_size == 32) ? f32 : nir_f2f32(&b_, f32);
        nir_def *lsb = nir_iand_imm(&b_, nir_ushr_imm(&b_, v, 16), 1);
        nir_def *rnd = nir_iadd_imm(&b_, nir_iadd(&b_, v, lsb), 0x7FFF);
        nir_def *res16 = nir_ushr_imm(&b_, rnd, 16);
        nir_def *is_nan = nir_fneu(&b_, v, v);
        nir_def *nan16 = nir_ior_imm(&b_, nir_ushr_imm(&b_, v, 16), 0x0040);
        return nir_u2u16(&b_, nir_bcsel(&b_, is_nan, nan16, res16));
    }

    uint32_t nir_bit_size_for_scalar(const AirType &t) const;

    bool is_fp_type(uint32_t tid) const;

    bool is_simdgroup_matrix_type(uint32_t tid) const;

    bool is_simdgroup_event_ptr_type(uint32_t tid) const;

    void scan_entry_uses_sgm(const AirFunction &entry_fn);

    uint32_t find_int_tid(uint32_t bits) const {
        if (!cur_mod_) return 0u;
        for (uint32_t i = 0; i < cur_mod_->types.size(); ++i) {
            if (cur_mod_->types[i].kind == TypeKind::Integer && cur_mod_->types[i].bit_width == bits) return i;
        }
        return 0u;
    }

    PointerRef offset_ptr_bytes(PointerRef p, nir_def *delta_bytes);

    // Apple AGX / M1-verified 8x8 simdgroup_matrix lane mapping inside a 32-lane virtual simdgroup:
    // sg_lane = subgroup_invocation & 31 (bits b4 b3 b2 b1 b0)
    // row = b4 b2 b1 = ((sg_lane >> 4) << 2) | ((sg_lane >> 1) & 3)
    // col_pair q = b3 b0 = (((sg_lane >> 3) & 1) << 1) | (sg_lane & 1), cols c0=2*q, c1=2*q+1.
    void sgm_coords(nir_def *&sg_lane, nir_def *&r, nir_def *&c0, nir_def *&c1);

    bool get_vec_info(uint32_t tid, uint32_t &ncomp, uint32_t &bit_size, bool &is_fp) const;

    const struct glsl_type *glsl_type_for(uint32_t tid) const;

    nir_alu_type nir_alu_type_for(uint32_t tid) const;

    nir_variable *create_temp_var(const struct glsl_type *gt, const char *prefix);

    uint32_t stage_desc_set() const {
        return (entry_.stage == AirStage::Fragment && opts_.fs_desc_set_1) ? 1u : 0u;
    }

    nir_def *make_bindless_handle(uint32_t desc_set, uint32_t desc_slot) {
        struct _nir_bindless_resource_ir3_indices idx{};
        idx.desc_set = desc_set;
        // Direct descriptor-table slots (< 256) are always backed by zero-initialized valid
        // hardware descriptors (fault-free under culled-draw speculation, matching Mesa tu_shader.cc).
        idx.access = (desc_slot < 256u)
                         ? ACCESS_CAN_SPECULATE
                         : static_cast<enum gl_access_qualifier>(0);
        return _nir_build_bindless_resource_ir3(&b_, 32, nir_imm_int(&b_, static_cast<int>(desc_slot)), idx);
    }

    nir_def *make_bindless_handle_dynamic(uint32_t desc_set, nir_def *desc_slot) {
        struct _nir_bindless_resource_ir3_indices idx{};
        idx.desc_set = desc_set;
        return _nir_build_bindless_resource_ir3(&b_, 32, as_u32(desc_slot), idx);
    }

    nir_def *effective_global_va(const PointerRef &p);

    static bool gfx_buf_va_table_env_enabled();

    bool can_materialize_buffer_va(const PointerRef &p) const;

    nir_def *materialize_buffer_va(const PointerRef &p);

    nir_def *materialize_ptr_ref_as_u64(const PointerRef &p, int depth = 0);

    nir_def *materialize_ptr_as_u64(const AirVal &v);

    void unwrap_ssa_operand(AirVal &v, uint32_t expected_tid);

    static constexpr uint32_t kTier2MaxTexSlots = 65536u;
    static constexpr uint32_t kTier2MaxSmpSlots = 4096u;

    nir_def *make_clamped_tier2_slot(const PointerRef &p, uint32_t limit);

    nir_def *make_tex_bindless_handle(const PointerRef &p);

    // Adreno `stib.b.typed` ignores NIR `image_store` src[4] (`lod`) and writes the descriptor's
    // base mip level. When per-mip table emission is enabled (`opts_.enable_tex_mip_table` or
    // `A830_AIR_ENABLE_TEX_MIP_TABLE=1`), redirect non-zero/dynamic lod writes on a direct bindless
    // texture to the runtime-populated per-mip descriptor table at slots 232..247.
    nir_def *make_tex_mip_write_bindless_handle(const PointerRef &p,
                                                nir_def *lod,
                                                bool &out_redirected);

    nir_def *make_sampler_bindless_handle(const PointerRef &p);

    nir_def *emit_tex_query(const PointerRef &tex_ptr,
                            uint32_t eff_tex_dim,
                            bool is_array,
                            nir_texop op,
                            nir_def *lod,
                            uint32_t &out_res_comps);

    static void parse_tex_dim_from_intrinsic(const std::string &name, uint32_t &dim, bool &is_array);

    nir_def *as_u32(nir_def *v) {
        if (!v) return nir_imm_int(&b_, 0);
        if (v->bit_size == 32) return v;
        if (v->bit_size == 1) return nir_b2i32(&b_, v);
        return nir_u2u32(&b_, v);
    }

    nir_def *as_i32_sext(nir_def *v) {
        if (!v) return nir_imm_int(&b_, 0);
        if (v->bit_size == 32) return v;
        if (v->bit_size == 1) return nir_bcsel(&b_, v, nir_imm_int(&b_, -1), nir_imm_int(&b_, 0));
        if (v->bit_size < 32) return nir_i2i32(&b_, v);
        return nir_u2u32(&b_, v);
    }

    nir_def *resize_vec(nir_def *v, uint32_t target_comps) {
        if (!v || v->num_components == target_comps) return v;
        nir_def *lanes[16];
        for (uint32_t i = 0; i < target_comps; ++i) {
            if (i < v->num_components) lanes[i] = nir_channel(&b_, v, i);
            else lanes[i] = nir_imm_zero(&b_, 1, v->bit_size);
        }
        return nir_vec(&b_, lanes, target_comps);
    }

    nir_def *cast_sysval_to_type(nir_def *v, uint32_t dst_tid);

    void record_binding(uint32_t kind, const AirArgMeta &arg, uint32_t desc_slot);

    bool bind_single_entry_arg(const AirArgMeta &arg,
                               uint32_t tid,
                               std::unordered_set<uint32_t> &explicit_frag_vars,
                               uint32_t &next_frag_var,
                               uint32_t &next_vert_attr,
                               AirVal &av);

    bool bind_entry_args(const AirFunction &fn, std::unordered_map<uint32_t, AirVal> &vals);

    AirVal make_zero_val(uint32_t tid);

    nir_def *make_scalar_const_float(uint32_t tid, uint64_t raw_bits);

    AirVal materialize_constant(const AirFunction &fn, const AirConstant &c);

    PointerRef materialize_global_ptr(uint32_t val_id, const AirGlobalVar &gv);

    void flatten_const_to_words(const AirConstant &c, std::vector<uint32_t> &words, uint32_t byte_off) const;

    std::unordered_map<uint32_t, AirVal> empty_map_;

    AirVal get_val(const AirFunction &fn,
                   const std::unordered_map<uint32_t, AirVal> &vals,
                   uint32_t val_id);

    nir_def *load_func_constant(uint32_t fc_index, uint32_t dst_tid, nir_def *byte_offset);

    bool compute_gep(const AirFunction &fn,
                     const std::unordered_map<uint32_t, AirVal> &vals,
                     const PointerRef &base,
                     uint32_t src_elem_tid,
                     const std::vector<uint32_t> &idx_val_ids,
                     uint32_t result_ptr_tid,
                     AirVal &out);

    nir_def *load_from_word_array(nir_variable *var, nir_def *byte_off, uint32_t dst_tid);

    void store_to_word_array(nir_variable *var, nir_def *byte_off, nir_def *val, uint32_t val_tid);

    bool resolve_argbuf_ptr_field(const PointerRef &ab_ptr,
                                  uint32_t byte_off,
                                  uint32_t res_ptr_tid,
                                  PointerRef &out_ptr,
                                  bool record_meta);

    nir_def *try_fold_const_global_load(nir_variable *var, nir_def *byte_off, uint32_t res_tid);

    bool lower_load(const PointerRef &ptr, uint32_t res_tid, uint32_t align, AirVal &out);

    static bool ptr_tree_is_dead_or_null(const PointerRef &p, int depth = 0);

    static bool ptr_tree_has_scalar_readable_leaf(const PointerRef &p, int depth = 0);

    static bool ptr_tree_has_writable_leaf(const PointerRef &p, int depth = 0);

    bool lower_store(const PointerRef &ptr, const AirVal &val, uint32_t align);

    bool lower_cast_val(const AirVal &src, uint32_t dst_tid, uint32_t opcode, AirVal &out);

    nir_def *lower_air_convert(const std::string &name, nir_def *src);

    nir_atomic_op map_atomic_op(const std::string &op_str, bool is_signed, bool is_fp);

    bool lower_atomic_rmw(const PointerRef &ptr,
                          nir_atomic_op aop,
                          nir_def *val,
                          bool force_local,
                          nir_def *&out_def);

    bool lower_atomic_cmpxchg(const PointerRef &ptr,
                              nir_def *cmp,
                              nir_def *nw,
                              bool force_local,
                              nir_def *&out_def);

    bool lower_texture_call(const std::string &name,
                            const AirInst &inst,
                            const std::vector<AirVal> &args,
                            AirVal &out);

    const AirFunction *cur_fn_ = nullptr;
    // CFG shape of the function being lowered (diagnostics only)
    bool cur_fn_is_dag_ = true;
    uint32_t cur_fn_live_bbs_ = 0;
    uint32_t cur_fn_total_bbs_ = 0;

    bool lower_intrinsic_call(const std::string &name,
                              const AirInst &inst,
                              const std::vector<AirVal> &args,
                              AirVal &out);

    bool emit_stage_outputs(const AirVal &ret_val);

    bool emit_stage_outputs_list(const std::vector<AirOutputMeta> &outputs_list, const AirVal &ret_val);

    bool lower_non_term_inst(const AirFunction &fn,
                             const AirInst &inst,
                             std::unordered_map<uint32_t, AirVal> &vals);

    static void remap_val_types(AirVal &v, const AirModule &dst_mod, uint32_t dst_tid);

    bool inline_call_target(const AirModule &target_mod,
                            const AirFunction &target_fn,
                            const std::vector<AirVal> &cargs,
                            uint32_t caller_ret_tid,
                            AirVal &out_ret,
                            const std::unordered_map<uint32_t, FuncConstBinding> *callee_fcs);

    bool resolve_stitch_callee(const StitchGraphDef &graph,
                               const std::string &raw_name,
                               const AirModule *&out_mod,
                               const AirFunction *&out_fn,
                               const std::unordered_map<uint32_t, FuncConstBinding> *&out_fcs,
                               const StitchGraphDef *&out_sub_graph) const;

    bool inline_stitch_graph(const StitchGraphDef &graph,
                             const std::vector<AirVal> &inputs,
                             const AirModule *caller_mod,
                             uint32_t caller_ret_tid,
                             AirVal &out_ret,
                             const AirModule **out_ret_mod,
                             uint32_t *out_ret_tid);

    NirBuildOutput run_standalone_stitch();

    // Unified recursive spill/reload slot for cross-BB values, PHIs, and multi-exit returns
    // (SSA, Pointer, or arbitrarily nested Struct/Array aggregates; B1-P0.5 & B1-P0.6).
    // Mesa's nir_lower_vars_to_ssa converts all of these temp vars back into pure SSA!
    struct SpillSlot {
        uint32_t type_id = 0;
        bool is_ptr_offset = false;
        bool is_agg = false;
        bool has_ptr_tmpl = false;
        bool has_null_state = false;
        nir_variable *var = nullptr;            // SSA value or Pointer byte_offset
        nir_variable *global_va_var = nullptr;  // optional u64 GPU VA for PtrKind::GlobalAddr
        nir_variable *null_tex_var = nullptr;   // optional i1 for Pointer/Texture null state or Selected cond
        nir_variable *base_id_var = nullptr;    // optional u32 base selector for multi-base Pointer PHIs/spills
        PointerRef ptr_tmpl{};                  // local template for pointer fields inside nested aggregates / returns
        std::vector<PointerRef> multi_bases;    // distinct active storage bases when base_id_var != nullptr
        std::vector<SpillSlot> agg_children;    // recursive child slots for nested Struct/Array aggregates
    };

    bool create_spill_slot_rec(uint32_t tid, const char *prefix, SpillSlot &out, uint32_t &leaf_budget, int depth);

    bool create_spill_slot(uint32_t tid, const char *prefix, SpillSlot &out);

    struct PrePtrSummary {
        PointerRef tmpl{};
        bool has_tmpl = false;
        std::vector<PointerRef> bases;
        bool maybe_null = false;
    };

    struct CalleePrepassMemo {
        std::unordered_map<uint32_t, PointerRef> ret_ptr_templates;
        std::unordered_map<uint32_t, std::vector<PointerRef>> ret_ptr_multi_bases;
        std::unordered_set<uint32_t> ret_ptr_maybe_null;
        std::unordered_map<uint32_t, std::map<std::vector<uint32_t>, PrePtrSummary>> ret_agg_ptr_fields;
    };

    struct PreAllocaState {
        uint32_t next_synth_id = 1u;
        uint64_t mutations = 0u;
        uint64_t any_mut_gen = 0u;
        uint64_t cycles_seen = 0u;
        uint64_t callee_calls = 0u;
        std::unordered_map<uint64_t, uint64_t> alloca_ver;
        std::unordered_map<uint64_t, std::unordered_map<uint64_t, PrePtrSummary>> slot_summaries;
        std::unordered_map<uint64_t, PrePtrSummary> all_summaries;
        std::unordered_set<uint64_t> has_dyn_store;
        std::unordered_map<std::string, CalleePrepassMemo> callee_memo;
    };

    static void append_u64_sig(std::string &out, uint64_t v);

    static void append_ptr_ref_sig(std::string &out, const PointerRef &p, uint32_t depth = 0u);

    static void append_pre_summary_sig(std::string &out, const PrePtrSummary &sum);

    struct PrePtrAnalysis {
        std::unordered_map<uint32_t, PointerRef> ptr_templates;
        std::unordered_map<uint32_t, std::vector<PointerRef>> ptr_multi_bases;
        std::unordered_set<uint32_t> ptr_maybe_null;
        std::unordered_map<uint32_t, std::map<std::vector<uint32_t>, PrePtrSummary>> agg_ptr_fields;
    };

    static uint64_t pre_alloca_key(const PointerRef &p);

    static bool is_synth_local_alloca(const PointerRef &p);

    static bool is_better_ptr_tmpl(const PointerRef &cand, const PointerRef *cur);

    static bool merge_pre_summary(PrePtrSummary &dst, const PrePtrSummary &src, bool &changed, bool filter_synth = false);

    bool compute_agg_path_byte_offset(uint32_t agg_tid,
                                      const std::vector<uint32_t> &path,
                                      uint64_t &out_off) const;

    void collect_agg_ptr_paths(uint32_t tid,
                               std::vector<uint32_t> &cur_path,
                               uint64_t cur_off,
                               std::vector<std::pair<std::vector<uint32_t>, uint64_t>> &out,
                               uint32_t depth = 0) const;

    void seed_pre_agg_from_airval(const AirVal &av,
                                  std::vector<uint32_t> &path,
                                  std::map<std::vector<uint32_t>, PrePtrSummary> &out,
                                  uint32_t depth = 0) const;

    void trace_const_ptr_chain(const AirFunction &fn,
                               uint32_t start_vid,
                               uint32_t fallback_pointee_tid,
                               uint64_t &out_bo,
                               bool &out_is_const,
                               uint32_t &out_root_vid) const;

    bool run_ptr_prepass(const AirFunction &fn,
                         PrePtrAnalysis &an,
                         PreAllocaState &alloca_state,
                         std::unordered_set<const AirFunction *> &visiting,
                         uint32_t depth);

    bool lower_function(const AirFunction &fn,
                        std::unordered_map<uint32_t, AirVal> &vals,
                        bool is_entry,
                        AirVal &out_ret);
};

#pragma GCC visibility pop
#endif // A830_AIR_HAS_MESA

} // namespace a830::air
