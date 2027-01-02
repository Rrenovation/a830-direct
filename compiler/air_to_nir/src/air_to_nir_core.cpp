// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "air_to_nir_internal.hpp"

namespace a830::air {

#ifdef A830_AIR_HAS_MESA

bool eval_const_u64(nir_def *d, uint64_t &out, unsigned chan, int depth) {
    if (!d || depth > 24 || chan >= d->num_components) return false;
    nir_instr *ins = nir_def_instr(d);
    if (!ins) return false;
    const unsigned bs = d->bit_size;
    const uint64_t mask = mask_for_bits(bs);
    if (ins->type == nir_instr_type_load_const) {
        auto *lc = nir_instr_as_load_const(ins);
        out = lc->value[chan].u64 & mask;
        return true;
    }
    if (ins->type == nir_instr_type_alu) {
        auto *alu = nir_instr_as_alu(ins);
        auto eval_src = [&](unsigned si, uint64_t &v) -> bool {
            if (si >= nir_op_infos[alu->op].num_inputs) return false;
            nir_def *sd = alu->src[si].src.ssa;
            if (!sd) return false;
            const unsigned sc = (nir_op_infos[alu->op].input_sizes[si] == 1)
                                    ? alu->src[si].swizzle[0]
                                    : alu->src[si].swizzle[chan];
            return eval_const_u64(sd, v, sc, depth + 1);
        };
        uint64_t a = 0, b = 0;
        switch (alu->op) {
            case nir_op_mov:
                if (!eval_src(0, a)) return false;
                out = a & mask;
                return true;
            case nir_op_vec2:
            case nir_op_vec3:
            case nir_op_vec4:
            case nir_op_vec5:
            case nir_op_vec8:
            case nir_op_vec16:
                if (!eval_src(chan, a)) return false;
                out = a & mask;
                return true;
            case nir_op_i2i1:
                if (!eval_src(0, a)) return false;
                out = (a != 0) ? 1u : 0u;
                return true;
            case nir_op_b2i8:
            case nir_op_b2i16:
            case nir_op_b2i32:
            case nir_op_b2i64:
                if (!eval_src(0, a)) return false;
                out = (a & 1u) ? 1u : 0u;
                return true;
            case nir_op_u2u8:
            case nir_op_u2u16:
            case nir_op_u2u32:
            case nir_op_u2u64:
                if (!eval_src(0, a)) return false;
                out = a & mask;
                return true;
            case nir_op_i2i8:
            case nir_op_i2i16:
            case nir_op_i2i32:
            case nir_op_i2i64: {
                if (!eval_src(0, a)) return false;
                const unsigned sbs = alu->src[0].src.ssa->bit_size;
                out = static_cast<uint64_t>(sext_bits(a, sbs)) & mask;
                return true;
            }
            case nir_op_inot:
                if (!eval_src(0, a)) return false;
                out = (~a) & mask;
                return true;
            case nir_op_ineg:
                if (!eval_src(0, a)) return false;
                out = (uint64_t(0) - a) & mask;
                return true;
            case nir_op_iand: {
                const bool ok0 = eval_src(0, a);
                if (ok0 && (a & mask) == 0) { out = 0; return true; }
                const bool ok1 = eval_src(1, b);
                if (ok1 && (b & mask) == 0) { out = 0; return true; }
                if (ok0 && ok1) { out = (a & b) & mask; return true; }
                return false;
            }
            case nir_op_ior: {
                const bool ok0 = eval_src(0, a);
                if (ok0 && (a & mask) == mask) { out = mask; return true; }
                const bool ok1 = eval_src(1, b);
                if (ok1 && (b & mask) == mask) { out = mask; return true; }
                if (ok0 && ok1) { out = (a | b) & mask; return true; }
                return false;
            }
            case nir_op_ixor:
                if (!eval_src(0, a) || !eval_src(1, b)) return false;
                out = (a ^ b) & mask;
                return true;
            case nir_op_iadd:
                if (!eval_src(0, a) || !eval_src(1, b)) return false;
                out = (a + b) & mask;
                return true;
            case nir_op_isub:
                if (!eval_src(0, a) || !eval_src(1, b)) return false;
                out = (a - b) & mask;
                return true;
            case nir_op_imul:
                if (!eval_src(0, a) || !eval_src(1, b)) return false;
                out = (a * b) & mask;
                return true;
            case nir_op_udiv: {
                if (!eval_src(0, a) || !eval_src(1, b)) return false;
                const uint64_t ua = a & mask, ub = b & mask;
                if (ub == 0) return false;
                out = (ua / ub) & mask;
                return true;
            }
            case nir_op_umod: {
                if (!eval_src(0, a) || !eval_src(1, b)) return false;
                const uint64_t ua = a & mask, ub = b & mask;
                if (ub == 0) return false;
                out = (ua % ub) & mask;
                return true;
            }
            case nir_op_idiv: {
                if (!eval_src(0, a) || !eval_src(1, b)) return false;
                const int64_t sa = sext_bits(a, bs), sb = sext_bits(b, bs);
                if (sb == 0 || (sa == INT64_MIN && sb == -1)) return false;
                out = static_cast<uint64_t>(sa / sb) & mask;
                return true;
            }
            case nir_op_irem: {
                if (!eval_src(0, a) || !eval_src(1, b)) return false;
                const int64_t sa = sext_bits(a, bs), sb = sext_bits(b, bs);
                if (sb == 0 || (sa == INT64_MIN && sb == -1)) return false;
                out = static_cast<uint64_t>(sa % sb) & mask;
                return true;
            }
            case nir_op_umin:
                if (!eval_src(0, a) || !eval_src(1, b)) return false;
                out = std::min(a & mask, b & mask);
                return true;
            case nir_op_umax:
                if (!eval_src(0, a) || !eval_src(1, b)) return false;
                out = std::max(a & mask, b & mask);
                return true;
            case nir_op_imin:
                if (!eval_src(0, a) || !eval_src(1, b)) return false;
                out = static_cast<uint64_t>(std::min(sext_bits(a, bs), sext_bits(b, bs))) & mask;
                return true;
            case nir_op_imax:
                if (!eval_src(0, a) || !eval_src(1, b)) return false;
                out = static_cast<uint64_t>(std::max(sext_bits(a, bs), sext_bits(b, bs))) & mask;
                return true;
            case nir_op_ishl: {
                if (!eval_src(0, a) || !eval_src(1, b)) return false;
                const unsigned sh = static_cast<unsigned>(b) & (bs - 1u);
                out = (sh < 64u) ? ((a << sh) & mask) : 0u;
                return true;
            }
            case nir_op_ushr: {
                if (!eval_src(0, a) || !eval_src(1, b)) return false;
                const unsigned sh = static_cast<unsigned>(b) & (bs - 1u);
                out = (sh < 64u) ? ((a & mask) >> sh) : 0u;
                return true;
            }
            case nir_op_ishr: {
                if (!eval_src(0, a) || !eval_src(1, b)) return false;
                const unsigned sh = static_cast<unsigned>(b) & (bs - 1u);
                const int64_t sa = sext_bits(a, bs);
                out = (sh < 64u) ? (static_cast<uint64_t>(sa >> sh) & mask) : 0u;
                return true;
            }
            case nir_op_ieq:
            case nir_op_ine:
            case nir_op_ult:
            case nir_op_uge:
            case nir_op_ilt:
            case nir_op_ige: {
                if (!eval_src(0, a) || !eval_src(1, b)) return false;
                const unsigned sbs = alu->src[0].src.ssa->bit_size;
                const uint64_t sm = mask_for_bits(sbs);
                const uint64_t ua = a & sm, ub = b & sm;
                bool r = false;
                if (alu->op == nir_op_ieq) r = (ua == ub);
                else if (alu->op == nir_op_ine) r = (ua != ub);
                else if (alu->op == nir_op_ult) r = (ua < ub);
                else if (alu->op == nir_op_uge) r = (ua >= ub);
                else if (alu->op == nir_op_ilt) r = (sext_bits(ua, sbs) < sext_bits(ub, sbs));
                else if (alu->op == nir_op_ige) r = (sext_bits(ua, sbs) >= sext_bits(ub, sbs));
                out = r ? 1u : 0u;
                return true;
            }
            case nir_op_bcsel: {
                uint64_t cond = 0;
                if (!eval_src(0, cond)) return false;
                if (!eval_src((cond & 1u) ? 1u : 2u, a)) return false;
                out = a & mask;
                return true;
            }
            default:
                return false;
        }
    }
    return false;
}

bool parse_user_locn_tag(const std::string &tag, uint32_t &out_locn) {
    static constexpr const char kPrefix[] = "user(locn";
    constexpr size_t kPreLen = sizeof(kPrefix) - 1;
    if (tag.size() <= kPreLen + 1 || tag.compare(0, kPreLen, kPrefix) != 0 || tag.back() != ')') {
        return false;
    }
    uint64_t v = 0;
    for (size_t i = kPreLen; i + 1 < tag.size(); ++i) {
        const char ch = tag[i];
        if (ch < '0' || ch > '9') return false;
        v = v * 10u + static_cast<uint64_t>(ch - '0');
        if (v > 1024u) return false;
    }
    out_locn = static_cast<uint32_t>(v);
    return true;
}

bool ptr_same_storage_base(const PointerRef &a, const PointerRef &b) {
    if (a.kind != b.kind || a.kind == PtrKind::Invalid || a.kind == PtrKind::Selected) return false;
    switch (a.kind) {
        case PtrKind::PredicatedOff:
        case PtrKind::GlobalAddr:
            return true;
        case PtrKind::LocalAlloca:
            if (a.local_var == nullptr && b.local_var == nullptr) {
                return a.metal_index != 0u && a.metal_index == b.metal_index;
            }
            return a.local_var != nullptr && a.local_var == b.local_var &&
                   a.local_elem_tid == b.local_elem_tid &&
                   a.local_is_typed_array == b.local_is_typed_array &&
                   a.local_is_scalar_or_vec == b.local_is_scalar_or_vec;
        case PtrKind::ConstGlobalData:
            return a.local_var != nullptr && a.local_var == b.local_var &&
                   a.metal_index == b.metal_index;
        case PtrKind::ThreadgroupBuffer:
            return a.shared_base == b.shared_base && a.dyn_shared_base == b.dyn_shared_base &&
                   a.metal_index == b.metal_index;
        case PtrKind::FuncConstGlobal:
            return a.fc_index == b.fc_index;
        case PtrKind::FunctionRef:
            return a.fn_ref == b.fn_ref && a.fn_ref_mod == b.fn_ref_mod;
        case PtrKind::VisibleFuncTable:
        case PtrKind::VisibleFuncPtr:
            return a.vft_location == b.vft_location;
        case PtrKind::BufferArray:
            return a.metal_index == b.metal_index && a.array_length == b.array_length;
        default:
            return a.metal_index == b.metal_index && a.desc_slot == b.desc_slot &&
                   a.is_null_tex == b.is_null_tex &&
                   a.is_resource_array_ptr == b.is_resource_array_ptr &&
                   a.array_length == b.array_length;
    }
}

bool collect_ptr_active_bases(const PointerRef &p,
                                     std::vector<PointerRef> &out,
                                     size_t max_bases,
                                     int depth) {
    if (depth > 32) return false;
    if (p.kind == PtrKind::Invalid || p.kind == PtrKind::PredicatedOff) return true;
    if (p.kind == PtrKind::Selected) {
        if (p.sel_true && !collect_ptr_active_bases(*p.sel_true, out, max_bases, depth + 1)) return false;
        if (p.sel_false && !collect_ptr_active_bases(*p.sel_false, out, max_bases, depth + 1)) return false;
        return true;
    }
    if (p.kind == PtrKind::Texture && p.is_null_tex) return true;
    for (const auto &e : out) {
        if (ptr_same_storage_base(e, p)) return true;
    }
    if (out.size() >= max_bases) return false;
    PointerRef leaf = p;
    leaf.byte_offset = nullptr;
    leaf.null_tex_cond = nullptr;
    leaf.sel_cond = nullptr;
    leaf.sel_true.reset();
    leaf.sel_false.reset();
    out.push_back(std::move(leaf));
    return true;
}

AirToNirLowerer::AirToNirLowerer(struct ir3_compiler *compiler,
                const AirModule &mod,
                const AirEntryPointMeta &entry,
                const LoweringOptions &opts)
    : compiler_(compiler), cur_mod_(&mod), entry_(entry), opts_(opts),
      cur_func_constants_(&opts.func_constants) {}


NirBuildOutput AirToNirLowerer::run() {
    NirBuildOutput out;
    if (!opts_.standalone_stitch_symbol.empty()) {
        return run_standalone_stitch();
    }
    const AirFunction *entry_fn = cur_mod_->lookup_function(entry_.func_val_id);
    if (!entry_fn || entry_fn->is_declaration) {
        out.status = A830_AIR_ERR_FUNCTION_NOT_FOUND;
        out.error_detail = "entry function body missing: " + entry_.func_name;
        return out;
    }

    mesa_shader_stage stage = MESA_SHADER_COMPUTE;
    if (entry_.stage == AirStage::Vertex) stage = MESA_SHADER_VERTEX;
    else if (entry_.stage == AirStage::Fragment) stage = MESA_SHADER_FRAGMENT;

    b_ = nir_builder_init_simple_shader(stage, ir3_get_compiler_options(compiler_),
                                        "%s", entry_.func_name.c_str());
    b_.shader->info.internal = false;
    b_.shader->info.use_legacy_math_rules = false;
    b_.shader->info.num_ubos = 0;
    b_.shader->info.num_ssbos = 0;
    b_.shader->info.shared_size = 0;

    if (stage == MESA_SHADER_COMPUTE) {
        const bool has_fixed_ls =
            (opts_.local_size_override[0] || opts_.local_size_override[1] || opts_.local_size_override[2]) ||
            (entry_.reqd_workgroup_size[0] || entry_.reqd_workgroup_size[1] || entry_.reqd_workgroup_size[2]);
        if (has_fixed_ls) {
            for (int i = 0; i < 3; ++i) {
                uint32_t ls = opts_.local_size_override[i];
                if (ls == 0) ls = entry_.reqd_workgroup_size[i];
                if (ls == 0) ls = 1u;
                b_.shader->info.workgroup_size[i] = static_cast<uint16_t>(ls);
                meta_.local_size[i] = ls;
            }
            b_.shader->info.workgroup_size_variable = false;
        } else {
            // Metal compute kernels receive threadsPerThreadgroup dynamically at dispatch time
            // via IR3_DP_CS(local_group_size_x..z); do not constant-fold {64,1,1}.
            for (int i = 0; i < 3; ++i) {
                b_.shader->info.workgroup_size[i] = 0;
                meta_.local_size[i] = 0;
            }
            b_.shader->info.workgroup_size_variable = true;
        }
    }

    // Record function constant metadata & enforce required function constants (Contract 7).
    for (const auto &fc : cur_mod_->func_constants) {
        A830AirFuncConstInfo info{};
        info.index = fc.index;
        info.type = encode_air_fc_type_str(fc.type_name);
        info.required = fc.required ? 1u : 0u;
        const bool supplied = cur_func_constants_->find(fc.index) != cur_func_constants_->end();
        info.specialized = supplied ? 1u : 0u;
        std::snprintf(info.name, sizeof(info.name), "%s", fc.user_name.c_str());
        meta_.func_constants.push_back(info);
        if (fc.required && !supplied) {
            fail(A830_AIR_ERR_MISSING_REQUIRED_FC,
                 "required Metal function constant missing: index=" +
                     std::to_string(fc.index) + " (" + fc.user_name + ")");
            ralloc_free(b_.shader);
            out.status = status_;
            out.error_detail = err_;
            return out;
        }
    }

    meta_.uses_bindless = opts_.bindless;

    // Execute module air.static_init constructors BEFORE bind_entry_args() so FC-derived
    // attribute indices (_ZL32__metal_implicit_attr_int_expr_*) and predicates
    // (__metal_implicit_fc_pred_*) are populated in const_global_shadow_!
    initialized_mods_.insert(cur_mod_);
    in_static_init_ = true;
    for (const auto &sfn : cur_mod_->functions) {
        const bool is_ctor = (sfn.section == "air.static_init") || starts_with(sfn.name, "_GLOBAL__sub_I_");
        if (!sfn.is_declaration && is_ctor && sfn.arg_value_ids.empty()) {
            std::unordered_map<uint32_t, AirVal> init_vals;
            AirVal init_ret;
            if (!lower_function(sfn, init_vals, false, init_ret)) {
                ralloc_free(b_.shader);
                out.status = status_;
                out.error_detail = err_;
                return out;
            }
        }
    }
    in_static_init_ = false;

    scan_entry_uses_sgm(*entry_fn);
    if (func_uses_sgm_) {
        meta_.uses_subgroups = true;
        meta_.uses_simdgroup_matrix = true;
    }

    // Bind entry function arguments (buffers, textures, samplers, system values, stage_in)
    // using resolved FC predicates & dynamic [[color(expr)]]/[[texture(expr)]]/[[buffer(expr)]] indices!
    std::unordered_map<uint32_t, AirVal> root_vals;
    if (!bind_entry_args(*entry_fn, root_vals)) {
        ralloc_free(b_.shader);
        out.status = status_;
        out.error_detail = err_;
        return out;
    }

    // Lower entry function body (with return emission -> NIR outputs).
    AirVal ret_dummy;
    if (!lower_function(*entry_fn, root_vals, true, ret_dummy) || status_ != A830_AIR_OK) {
        ralloc_free(b_.shader);
        out.status = (status_ != A830_AIR_OK) ? status_ : A830_AIR_ERR_NIR_LOWERING_FAILED;
        out.error_detail = err_;
        return out;
    }

    if (!finalize_dynamic_threadgroup_layout()) {
        ralloc_free(b_.shader);
        out.status = (status_ != A830_AIR_OK) ? status_ : A830_AIR_ERR_NIR_LOWERING_FAILED;
        out.error_detail = err_;
        return out;
    }

    if (uses_buffer_va_table_) {
        A830AirBinding vb{};
        vb.kind = A830_AIR_BIND_BUFFER_CONSTANT;
        vb.access = A830_AIR_ACCESS_READ;
        vb.metal_index = 31u;
        vb.desc_set = stage_desc_set();
        vb.desc_slot = 31u;
        vb.address_space = 2u;
        vb.buffer_size = 400u;
        std::snprintf(vb.name, sizeof(vb.name), "%s", "__nm_buf_va_table");
        meta_.bindings.push_back(vb);
    }

    if (mip_write_tex_index_ >= 0) {
        A830AirBinding mb{};
        mb.kind = A830_AIR_BIND_TEX_MIP_TABLE;
        mb.access = A830_AIR_ACCESS_WRITE;
        mb.metal_index = static_cast<uint32_t>(mip_write_tex_index_);
        mb.desc_set = stage_desc_set();
        mb.desc_slot = 232u;
        mb.buffer_size = 16u;
        std::snprintf(mb.name, sizeof(mb.name), "%s", "__nm_tex_mip_table");
        meta_.bindings.push_back(mb);
    }

    out.status = A830_AIR_OK;
    out.nir = b_.shader;
    out.meta = std::move(meta_);
    return out;
}


bool AirToNirLowerer::ptr_base_matches_result_ptr_type(const PointerRef &base, uint32_t res_ptr_tid) const {
    if (!cur_mod_ || res_ptr_tid >= cur_mod_->types.size()) return true;
    const AirType &rt = cur_mod_->types[res_ptr_tid];
    if (rt.kind != TypeKind::Pointer || rt.is_opaque_ptr) return true;
    if (base.kind == PtrKind::Invalid || base.kind == PtrKind::PredicatedOff) return true;
    const uint32_t etid = rt.elem_type;
    if (etid >= cur_mod_->types.size()) return true;
    const AirType &et = cur_mod_->types[etid];
    if (et.kind == TypeKind::Opaque) {
        if (et.name.find("texture") != std::string::npos || et.name.find("depth") != std::string::npos) {
            return base.kind == PtrKind::Texture;
        }
        if (et.name.find("sampler") != std::string::npos) {
            return base.kind == PtrKind::Sampler || base.kind == PtrKind::InlineSampler;
        }
        if (et.name.find("visible_function_table") != std::string::npos) {
            return base.kind == PtrKind::VisibleFuncTable;
        }
        return true;
    }
    if (base.kind == PtrKind::Texture || base.kind == PtrKind::Sampler ||
        base.kind == PtrKind::InlineSampler || base.kind == PtrKind::VisibleFuncTable) {
        return base.is_resource_array_ptr;
    }
    if (base.kind == PtrKind::VisibleFuncPtr || base.kind == PtrKind::FunctionRef) {
        return et.kind == TypeKind::Function;
    }
    return true;
}


bool AirToNirLowerer::can_scalar_load_from_ptr(const PointerRef &p, int depth) {
    if (depth > 16) return false;
    switch (p.kind) {
        case PtrKind::DeviceBuffer:
        case PtrKind::ConstantBuffer:
        case PtrKind::ThreadgroupBuffer:
        case PtrKind::ArgumentBuffer:
        case PtrKind::LocalAlloca:
        case PtrKind::ConstGlobalData:
        case PtrKind::FuncConstGlobal:
        case PtrKind::GlobalAddr:
        case PtrKind::PredicatedOff:
            return true;
        case PtrKind::Selected:
            return (p.sel_true && can_scalar_load_from_ptr(*p.sel_true, depth + 1)) ||
                   (p.sel_false && can_scalar_load_from_ptr(*p.sel_false, depth + 1));
        default:
            return false;
    }
}

bool AirToNirLowerer::unwrap_resource_array_type(uint32_t tid,
                                uint32_t &out_count,
                                uint32_t &out_elem_tid,
                                bool &out_wrapped_struct) const {
    out_count = 0;
    out_elem_tid = 0;
    out_wrapped_struct = false;
    if (!cur_mod_ || tid >= cur_mod_->types.size()) return false;
    const AirType &t = cur_mod_->types[tid];
    if (t.kind == TypeKind::Array && t.count > 0 && t.count <= 64u &&
        t.elem_type < cur_mod_->types.size() && cur_mod_->types[t.elem_type].kind == TypeKind::Pointer) {
        out_count = static_cast<uint32_t>(t.count);
        out_elem_tid = t.elem_type;
        return true;
    }
    if (t.kind == TypeKind::Struct && t.fields.size() == 1u) {
        const uint32_t ftid = t.fields[0];
        if (ftid < cur_mod_->types.size()) {
            const AirType &ft = cur_mod_->types[ftid];
            if (ft.kind == TypeKind::Array && ft.count > 0 && ft.count <= 64u &&
                ft.elem_type < cur_mod_->types.size() && cur_mod_->types[ft.elem_type].kind == TypeKind::Pointer) {
                out_count = static_cast<uint32_t>(ft.count);
                out_elem_tid = ft.elem_type;
                out_wrapped_struct = true;
                return true;
            }
        }
    }
    return false;
}


PointerRef AirToNirLowerer::make_resource_array_elem(const PointerRef &arr_ptr,
                                    uint32_t elem_idx,
                                    uint32_t pointee_tid,
                                    bool emit_zero_off) {
    PointerRef ep = arr_ptr;
    ep.is_resource_array_ptr = false;
    ep.array_length = 1u;
    ep.metal_index = arr_ptr.metal_index + elem_idx;
    ep.desc_slot = arr_ptr.desc_slot + elem_idx;
    if (pointee_tid) ep.pointee_tid = pointee_tid;
    ep.byte_offset = emit_zero_off ? nir_imm_int(&b_, 0) : nullptr;
    return ep;
}


PointerRef AirToNirLowerer::resolve_resource_array_ptr_load(const PointerRef &arr_ptr, nir_def *off, uint32_t pointee_tid) {
    const uint32_t count = std::min<uint32_t>(std::max(1u, arr_ptr.array_length), 64u);
    uint64_t bo = 0;
    if (eval_const_u64(off, bo)) {
        const uint32_t ei = static_cast<uint32_t>(bo / 8u);
        if (ei < count) {
            return make_resource_array_elem(arr_ptr, ei, pointee_tid);
        }
        PointerRef inv{};
        inv.kind = (arr_ptr.kind == PtrKind::Texture) ? PtrKind::Texture : PtrKind::Invalid;
        inv.is_null_tex = (arr_ptr.kind == PtrKind::Texture);
        if (arr_ptr.kind == PtrKind::Texture) inv.null_tex_cond = nir_imm_true(&b_);
        inv.pointee_tid = pointee_tid;
        inv.byte_offset = nir_imm_int(&b_, 0);
        return inv;
    }
    auto build_tree = [&](auto &self, uint32_t lo, uint32_t hi) -> PointerRef {
        if (lo + 1u >= hi) {
            return make_resource_array_elem(arr_ptr, lo, pointee_tid);
        }
        const uint32_t mid = lo + (hi - lo) / 2u;
        nir_def *cond = (lo + 1u == mid)
                            ? nir_ieq(&b_, off, nir_imm_intN_t(&b_, static_cast<uint64_t>(lo) * 8u, off->bit_size))
                            : nir_ult(&b_, off, nir_imm_intN_t(&b_, static_cast<uint64_t>(mid) * 8u, off->bit_size));
        return combine_selected_ptrs(cond, self(self, lo, mid), self(self, mid, hi), pointee_tid);
    };
    return build_tree(build_tree, 0u, count);
}


void AirToNirLowerer::collect_type_ptr_offsets(uint32_t tid,
                              uint64_t base_off,
                              std::vector<uint64_t> &out,
                              uint32_t depth) const {
    if (!cur_mod_ || tid >= cur_mod_->types.size() || depth > 12u || out.size() >= 256u) return;
    const AirType &t = cur_mod_->types[tid];
    if (t.kind == TypeKind::Pointer && !is_simdgroup_event_ptr_type(tid)) {
        out.push_back(base_off);
        return;
    }
    if (t.kind == TypeKind::Struct) {
        for (uint32_t fi = 0; fi < t.fields.size() && out.size() < 256u; ++fi) {
            collect_type_ptr_offsets(t.fields[fi], base_off + cur_mod_->struct_field_offset(tid, fi), out, depth + 1u);
        }
        return;
    }
    if (t.kind == TypeKind::Array && t.count > 0 && t.count <= 64u) {
        const uint32_t esz = cur_mod_->type_size_bytes(t.elem_type);
        const uint32_t eal = cur_mod_->type_align_bytes(t.elem_type);
        const uint32_t stride = (eal > 1u) ? ((esz + eal - 1u) & ~(eal - 1u)) : esz;
        for (uint64_t ei = 0; ei < t.count && out.size() < 64u; ++ei) {
            collect_type_ptr_offsets(t.elem_type, base_off + ei * stride, out, depth + 1u);
        }
    }
}


PointerRef AirToNirLowerer::combine_selected_ptrs(nir_def *cond,
                                 const PointerRef &t,
                                 const PointerRef &f,
                                 uint32_t ptid) {
    const bool t_inv = (t.kind == PtrKind::Invalid);
    const bool f_inv = (f.kind == PtrKind::Invalid);
    if (t_inv && f_inv) {
        PointerRef r{};
        r.kind = PtrKind::Invalid;
        r.is_null_or_dead_const = (t.is_null_or_dead_const && f.is_null_or_dead_const);
        r.pointee_tid = ptid;
        r.byte_offset = nir_imm_int(&b_, 0);
        if (t.null_tex_cond || f.null_tex_cond) {
            r.null_tex_cond = nir_imm_true(&b_);
        }
        return r;
    }
    if (t_inv || (t.kind == PtrKind::Texture && t.is_null_tex && !t.null_tex_cond &&
                  f.kind == PtrKind::Texture && !f.is_null_tex)) {
        PointerRef r = f;
        if (ptid) r.pointee_tid = ptid;
        nir_def *fn = f.null_tex_cond ? f.null_tex_cond : nir_imm_bool(&b_, f.is_null_tex);
        r.null_tex_cond = nir_bcsel(&b_, cond, nir_imm_true(&b_), fn);
        return r;
    }
    if (f_inv || (f.kind == PtrKind::Texture && f.is_null_tex && !f.null_tex_cond &&
                  t.kind == PtrKind::Texture && !t.is_null_tex)) {
        PointerRef r = t;
        if (ptid) r.pointee_tid = ptid;
        nir_def *tn = t.null_tex_cond ? t.null_tex_cond : nir_imm_bool(&b_, t.is_null_tex);
        r.null_tex_cond = nir_bcsel(&b_, cond, tn, nir_imm_true(&b_));
        return r;
    }
    if (ptr_same_storage_base(t, f)) {
        PointerRef r = t;
        if (ptid) r.pointee_tid = ptid;
        if (t.kind == PtrKind::GlobalAddr) {
            r.global_va = nir_bcsel(&b_, cond, effective_global_va(t), effective_global_va(f));
            r.byte_offset = nir_imm_int(&b_, 0);
        } else {
            nir_def *to = t.byte_offset ? t.byte_offset : nir_imm_int(&b_, 0);
            nir_def *fo = f.byte_offset ? f.byte_offset : nir_imm_int(&b_, 0);
            r.byte_offset = nir_bcsel(&b_, cond, as_u32(to), as_u32(fo));
            if (t.kind == PtrKind::VisibleFuncPtr && (t.vft_index || f.vft_index)) {
                nir_def *ti = t.vft_index ? t.vft_index : nir_imm_int(&b_, 0);
                nir_def *fi = f.vft_index ? f.vft_index : nir_imm_int(&b_, 0);
                r.vft_index = nir_bcsel(&b_, cond, ti, fi);
            }
        }
        if (t.null_tex_cond || f.null_tex_cond || t.is_null_tex || f.is_null_tex) {
            nir_def *tn = t.null_tex_cond ? t.null_tex_cond : nir_imm_bool(&b_, t.is_null_tex);
            nir_def *fn = f.null_tex_cond ? f.null_tex_cond : nir_imm_bool(&b_, f.is_null_tex);
            r.null_tex_cond = nir_bcsel(&b_, cond, tn, fn);
        }
        return r;
    }
    PointerRef sel{};
    sel.kind = PtrKind::Selected;
    sel.pointee_tid = ptid ? ptid : t.pointee_tid;
    sel.sel_cond = cond;
    auto tp = std::make_shared<PointerRef>(t);
    auto fp = std::make_shared<PointerRef>(f);
    nir_def *to = tp->byte_offset ? tp->byte_offset : nir_imm_int(&b_, 0);
    nir_def *fo = fp->byte_offset ? fp->byte_offset : nir_imm_int(&b_, 0);
    tp->byte_offset = nullptr;
    fp->byte_offset = nullptr;
    if (tp->null_tex_cond || fp->null_tex_cond || tp->is_null_tex || fp->is_null_tex) {
        nir_def *tn = tp->null_tex_cond ? tp->null_tex_cond : nir_imm_bool(&b_, tp->is_null_tex);
        nir_def *fn = fp->null_tex_cond ? fp->null_tex_cond : nir_imm_bool(&b_, fp->is_null_tex);
        sel.null_tex_cond = nir_bcsel(&b_, cond, tn, fn);
        tp->null_tex_cond = nullptr;
        fp->null_tex_cond = nullptr;
    }
    sel.sel_true = std::move(tp);
    sel.sel_false = std::move(fp);
    sel.byte_offset = nir_bcsel(&b_, cond, as_u32(to), as_u32(fo));
    return sel;
}


PointerRef AirToNirLowerer::load_local_ptr_slot(const LocalPtrSlot &lps, uint32_t ptid) {
    PointerRef p{};
    p.pointee_tid = ptid;
    if (lps.bases.empty()) {
        p.kind = PtrKind::Invalid;
        p.byte_offset = nir_imm_int(&b_, 0);
        if (lps.has_null_state) {
            p.is_null_or_dead_const = true;
            if (lps.null_var) {
                p.null_tex_cond = nir_load_var(&b_, lps.null_var);
            }
        }
        return p;
    }
    nir_def *loaded_bo = lps.offset_var ? nir_load_var(&b_, lps.offset_var) : nir_imm_int(&b_, 0);
    if (lps.bases.size() == 1u) {
        p = lps.bases[0];
        p.byte_offset = loaded_bo;
        p.pointee_tid = ptid;
    } else {
        nir_def *bid = nir_load_var(&b_, lps.base_id_var);
        p = build_selected_ptr_tree_rec(lps.bases, 0u, lps.bases.size(), bid, loaded_bo, ptid);
    }
    if (lps.has_null_state && lps.null_var) {
        p.null_tex_cond = nir_load_var(&b_, lps.null_var);
    }
    return p;
}


bool AirToNirLowerer::store_local_ptr_slot(LocalPtrSlot &lps, const PointerRef &p, nir_def *cond) {
    if (!lps.base_id_var) {
        lps.base_id_var = create_temp_var(glsl_uint_type(), "lptr_bid");
        lps.offset_var = create_temp_var(glsl_uint_type(), "lptr_off");
        lps.null_var = create_temp_var(glsl_bool_type(), "lptr_null");
    }
    if (!collect_ptr_active_bases(p, lps.bases)) {
        return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "local pointer slot exceeded max distinct storage bases");
    }
    if (p.null_tex_cond || p.is_null_tex || p.kind == PtrKind::Invalid) {
        lps.has_null_state = true;
    }
    nir_def *bid = nir_imm_int(&b_, 0);
    if (!lps.bases.empty()) {
        if (!resolve_ptr_base_id_rec(p, lps.bases, bid)) return false;
    }
    nir_def *poff = p.byte_offset ? p.byte_offset : nir_imm_int(&b_, 0);
    nir_def *pnull = eval_ptr_null_flag_rec(p);
    if (cond) {
        nir_def *old_bid = nir_load_var(&b_, lps.base_id_var);
        nir_def *old_off = nir_load_var(&b_, lps.offset_var);
        nir_def *old_null = nir_load_var(&b_, lps.null_var);
        nir_store_var(&b_, lps.base_id_var, nir_bcsel(&b_, cond, bid, old_bid), 1);
        nir_store_var(&b_, lps.offset_var, nir_bcsel(&b_, cond, poff, old_off), 1);
        nir_store_var(&b_, lps.null_var, nir_bcsel(&b_, cond, pnull, old_null), 1);
    } else {
        nir_store_var(&b_, lps.base_id_var, bid, 1);
        nir_store_var(&b_, lps.offset_var, poff, 1);
        nir_store_var(&b_, lps.null_var, pnull, 1);
    }
    return true;
}


nir_def *AirToNirLowerer::eval_ptr_null_flag_rec(const PointerRef &p) {
    if (p.null_tex_cond) return p.null_tex_cond;
    if (p.kind == PtrKind::Selected && p.sel_cond && p.sel_true && p.sel_false) {
        return nir_bcsel(&b_, p.sel_cond, eval_ptr_null_flag_rec(*p.sel_true), eval_ptr_null_flag_rec(*p.sel_false));
    }
    return nir_imm_bool(&b_, p.is_null_tex || p.kind == PtrKind::Invalid);
}


bool AirToNirLowerer::resolve_ptr_base_id_rec(const PointerRef &p,
                             const std::vector<PointerRef> &bases,
                             nir_def *&out_id) {
    if (p.kind == PtrKind::Invalid || (p.kind == PtrKind::Texture && p.is_null_tex)) {
        out_id = nir_imm_int(&b_, 0);
        return true;
    }
    if (p.kind == PtrKind::Selected && p.sel_cond && p.sel_true && p.sel_false) {
        nir_def *tid_v = nullptr, *fid_v = nullptr;
        if (!resolve_ptr_base_id_rec(*p.sel_true, bases, tid_v) ||
            !resolve_ptr_base_id_rec(*p.sel_false, bases, fid_v)) {
            return false;
        }
        out_id = nir_bcsel(&b_, p.sel_cond, tid_v, fid_v);
        return true;
    }
    for (size_t k = 0; k < bases.size(); ++k) {
        if (ptr_same_storage_base(p, bases[k])) {
            out_id = nir_imm_int(&b_, static_cast<int>(k));
            return true;
        }
    }
    return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "multi-base pointer PHI/spill received untracked storage base");
}


PointerRef AirToNirLowerer::build_selected_ptr_tree_rec(const std::vector<PointerRef> &bases,
                                       size_t lo, size_t hi,
                                       nir_def *bid,
                                       nir_def *bo,
                                       uint32_t pointee_tid) {
    if (lo + 1 >= hi) {
        PointerRef leaf = bases[lo];
        leaf.byte_offset = bo;
        if (pointee_tid) leaf.pointee_tid = pointee_tid;
        return leaf;
    }
    const size_t mid = lo + (hi - lo) / 2u;
    PointerRef sel{};
    sel.kind = PtrKind::Selected;
    sel.pointee_tid = pointee_tid ? pointee_tid : bases[lo].pointee_tid;
    sel.byte_offset = bo;
    sel.sel_cond = (lo + 1 == mid) ? nir_ieq_imm(&b_, bid, static_cast<int>(lo))
                                   : nir_ult_imm(&b_, bid, static_cast<int>(mid));
    sel.sel_true = std::make_shared<PointerRef>(build_selected_ptr_tree_rec(bases, lo, mid, bid, nullptr, pointee_tid));
    sel.sel_false = std::make_shared<PointerRef>(build_selected_ptr_tree_rec(bases, mid, hi, bid, nullptr, pointee_tid));
    return sel;
}


bool AirToNirLowerer::eval_static_global_u32(uint32_t gvid, uint32_t &out_val) const {
    if (!cur_mod_ || gvid == UINT32_MAX) return false;
    const AirGlobalVar *gv = cur_mod_->lookup_global(gvid);
    if (!gv) return false;
    uint32_t mask = 0xFFFFFFFFu;
    uint32_t nbytes = 4u;
    if (gv->value_type_id < cur_mod_->types.size()) {
        const AirType &vt = cur_mod_->types[gv->value_type_id];
        if (vt.kind == TypeKind::Integer) {
            if (vt.bit_width <= 1u) { mask = 0x1u; nbytes = 1u; }
            else if (vt.bit_width <= 8u) { mask = 0xFFu; nbytes = 1u; }
            else if (vt.bit_width <= 16u) { mask = 0xFFFFu; nbytes = 2u; }
            else { mask = 0xFFFFFFFFu; nbytes = 4u; }
        }
    }
    // 1. Direct function constant global (including runtime copy mapped in global_to_fc_index)
    if (auto fcit = cur_mod_->global_to_fc_index.find(gvid); fcit != cur_mod_->global_to_fc_index.end()) {
        auto it = cur_func_constants_->find(fcit->second);
        if (it == cur_func_constants_->end()) {
            out_val = 0u;
            return true;
        }
        const FuncConstBinding &fb = it->second;
        const size_t valid = (fb.size > 0 && fb.size <= sizeof(fb.data)) ? static_cast<size_t>(fb.size) : sizeof(fb.data);
        uint32_t raw = 0u;
        const size_t cp = std::min<size_t>(nbytes, valid);
        if (cp > 0) std::memcpy(&raw, fb.data, cp);
        if (mask == 0x1u) out_val = (raw & 0xFFu) ? 1u : 0u;
        else out_val = raw & mask;
        return true;
    }
    // 2. Derived static_init global tracked in const_global_shadow_
    const std::pair<const AirModule *, uint32_t> gkey{cur_mod_, gvid};
    if (auto pit = const_global_ptrs_.find(gkey); pit != const_global_ptrs_.end() && pit->second.local_var) {
        auto sit = const_global_shadow_.find(pit->second.local_var);
        if (sit != const_global_shadow_.end() && !sit->second.empty()) {
            const uint32_t raw = sit->second[0];
            out_val = (mask == 0x1u) ? ((raw & 0xFFu) ? 1u : 0u) : (raw & mask);
            return true;
        }
        return false;
    }
    // 3. Untouched global with static constant initializer
    if (gv->init_val_id > 0) {
        const AirConstant *ic = cur_mod_->lookup_constant(nullptr, gv->init_val_id - 1u);
        if (ic) {
            if (ic->kind == ValueKind::ConstNull) { out_val = 0u; return true; }
            if (ic->kind == ValueKind::ConstInt) {
                const uint32_t raw = static_cast<uint32_t>(ic->int_val);
                out_val = (mask == 0x1u) ? ((raw & 0xFFu) ? 1u : 0u) : (raw & mask);
                return true;
            }
        }
    }
    return false;
}


nir_def *AirToNirLowerer::threadgroup_offset(const PointerRef &ptr, nir_def *off) {
    if (ptr.dyn_shared_base) {
        return nir_iadd(&b_, off, ptr.dyn_shared_base);
    }
    return (ptr.shared_base != 0u)
               ? nir_iadd_imm(&b_, off, static_cast<int>(ptr.shared_base))
               : off;
}


bool AirToNirLowerer::finalize_dynamic_threadgroup_layout() {
    if (dyn_tg_base_lcs_.empty()) return true;
    const uint64_t raw_shared = static_cast<uint64_t>(b_.shader->info.shared_size);
    const uint64_t static_shared = (raw_shared + 15ULL) & ~15ULL;
    const uint64_t dyn_count = static_cast<uint64_t>(dyn_tg_base_lcs_.size());
    if (dyn_count >= 2ULL && opts_.bindless && entry_.stage == AirStage::Compute) {
        if (static_shared > 32768ULL || dyn_count > 32ULL) {
            return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE,
                        "dynamic [[threadgroup(N)]] shared memory layout exceeds 32 KiB / 32-slot Adreno limit");
        }
        uses_buffer_va_table_ = true;
        meta_.uses_bindless = true;
        for (size_t k = 0; k < dyn_tg_base_lcs_.size(); ++k) {
            nir_load_const_instr *lc = dyn_tg_base_lcs_[k];
            if (k == 0u) {
                lc->value[0].u32 = static_cast<uint32_t>(static_shared);
                continue;
            }
            b_.cursor = nir_before_instr(&lc->instr);
            nir_def *tbl = make_bindless_handle(stage_desc_set(), 31u);
            nir_def *off = nir_imm_int(&b_, static_cast<int>(256u + k * 4u));
            struct _nir_load_ubo_indices idx{};
            idx.access = static_cast<enum gl_access_qualifier>(
                ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE);
            idx.align_mul = 4u;
            idx.align_offset = 0u;
            idx.range_base = 0u;
            idx.range = 400u;
            nir_def *dyn_base = _nir_build_load_ubo(&b_, 1, 32, tbl, off, idx);
            nir_def_rewrite_uses(&lc->def, dyn_base);
            nir_instr_remove(&lc->instr);
        }
        b_.shader->info.shared_size = static_cast<uint32_t>(static_shared);
        return true;
    }
    const uint64_t extra_bytes = (dyn_count - 1ULL) * 4096ULL;
    if (static_shared > 32768ULL || extra_bytes > 32768ULL || static_shared + extra_bytes > 32768ULL) {
        return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE,
                    "dynamic [[threadgroup(N)]] shared memory layout exceeds 32 KiB Adreno limit");
    }
    for (size_t k = 0; k < dyn_tg_base_lcs_.size(); ++k) {
        dyn_tg_base_lcs_[k]->value[0].u32 =
            static_cast<uint32_t>(static_shared + static_cast<uint64_t>(k) * 4096ULL);
    }
    // Do not add a fake 4096 B placeholder for the sole/last dynamic [[threadgroup(N)]]
    // parameter: runtime adds its setThreadgroupMemoryLength:atIndex: directly to
    // shared_size_bytes (avoiding 4096 + 32768 double-counting while still placing any
    // earlier dynamic slots at 4096 B stride and failing closed on >4096 multi-slot).
    b_.shader->info.shared_size = static_cast<uint32_t>(static_shared + extra_bytes);
    return true;
}


bool AirToNirLowerer::type_uses_bfloat_rec(uint32_t tid, std::unordered_set<uint32_t> &vis, int depth) const {
    if (!cur_mod_ || tid >= cur_mod_->types.size()) return false;
    if (depth > 16) return true; // Fail closed on pathological type nesting
    if (!vis.insert(tid).second) return false;
    const AirType &t = cur_mod_->types[tid];
    if (t.kind == TypeKind::BFloat16) return true;
    if (t.kind == TypeKind::Vector || t.kind == TypeKind::Array) {
        return type_uses_bfloat_rec(t.elem_type, vis, depth + 1);
    }
    if (t.kind == TypeKind::Struct) {
        for (uint32_t f : t.fields) {
            if (type_uses_bfloat_rec(f, vis, depth + 1)) return true;
        }
    }
    return false;
}


bool AirToNirLowerer::type_uses_bfloat(uint32_t tid) const {
    std::unordered_set<uint32_t> vis;
    return type_uses_bfloat_rec(tid, vis, 0);
}


bool AirToNirLowerer::bf16_lowering_enabled() {
    static const bool sEn = []() {
        const char *e = std::getenv("NM_AIR_ENABLE_BF16");
        return !e || !e[0] || e[0] != '0';
    }();
    return sEn;
}


uint32_t AirToNirLowerer::nir_bit_size_for_scalar(const AirType &t) const {
    switch (t.kind) {
        case TypeKind::BFloat16: return 16u;
        case TypeKind::Half:   return opts_.allow_fp16 ? 16u : 32u;
        case TypeKind::Float:  return 32u;
        case TypeKind::Double: return 64u;
        case TypeKind::Integer:
            if (t.bit_width == 1) return 1u;
            if (t.bit_width <= 8) return 8u;
            if (t.bit_width <= 16) return 16u;
            if (t.bit_width <= 32) return 32u;
            return 64u;
        default: return 32u;
    }
}


bool AirToNirLowerer::is_fp_type(uint32_t tid) const {
    if (tid >= cur_mod_->types.size()) return false;
    const AirType &t = cur_mod_->types[tid];
    if (t.kind == TypeKind::Vector) return is_fp_type(t.elem_type);
    return t.kind == TypeKind::Half || t.kind == TypeKind::Float || t.kind == TypeKind::Double;
}


bool AirToNirLowerer::is_simdgroup_matrix_type(uint32_t tid) const {
    if (!cur_mod_ || tid >= cur_mod_->types.size()) return false;
    const AirType &t = cur_mod_->types[tid];
    if (t.kind != TypeKind::Vector || t.count != 64u || t.elem_type >= cur_mod_->types.size()) return false;
    const AirType &et = cur_mod_->types[t.elem_type];
    return et.kind == TypeKind::Half || et.kind == TypeKind::Float || et.kind == TypeKind::BFloat16;
}


bool AirToNirLowerer::is_simdgroup_event_ptr_type(uint32_t tid) const {
    if (!cur_mod_ || tid >= cur_mod_->types.size()) return false;
    const AirType &t = cur_mod_->types[tid];
    if (t.kind != TypeKind::Pointer || t.is_opaque_ptr || t.elem_type >= cur_mod_->types.size()) return false;
    const AirType &et = cur_mod_->types[t.elem_type];
    return et.kind == TypeKind::Opaque && contains(et.name, "simdgroup_event");
}


void AirToNirLowerer::scan_entry_uses_sgm(const AirFunction &entry_fn) {
    if (!cur_mod_) return;
    std::vector<const AirFunction *> work{&entry_fn};
    std::unordered_set<const AirFunction *> vis{&entry_fn};
    while (!work.empty()) {
        const AirFunction *fn = work.back();
        work.pop_back();
        for (const auto &bb : fn->blocks) {
            for (const auto &ins : bb.insts) {
                if (ins.kind != InstKind::Call) continue;
                const AirFunction *callee = cur_mod_->lookup_function(ins.callee_val_id);
                if (!callee) continue;
                if (starts_with(callee->name, "air.simdgroup_matrix_") ||
                    starts_with(callee->name, "air.simdgroup_async_copy_")) {
                    func_uses_sgm_ = true;
                    return;
                }
                if (!callee->is_declaration && vis.insert(callee).second) {
                    work.push_back(callee);
                }
            }
        }
    }
}


PointerRef AirToNirLowerer::offset_ptr_bytes(PointerRef p, nir_def *delta_bytes) {
    if (!delta_bytes) return p;
    if (p.kind == PtrKind::GlobalAddr) {
        nir_def *d64 = (delta_bytes->bit_size == 64) ? delta_bytes : nir_u2u64(&b_, delta_bytes);
        p.global_va = nir_iadd(&b_, effective_global_va(p), d64);
        p.byte_offset = nir_imm_int(&b_, 0);
    } else {
        nir_def *d32 = (delta_bytes->bit_size == 32) ? delta_bytes : nir_u2u32(&b_, delta_bytes);
        p.byte_offset = p.byte_offset ? nir_iadd(&b_, p.byte_offset, d32) : d32;
    }
    return p;
}


    // Apple AGX / M1-verified 8x8 simdgroup_matrix lane mapping inside a 32-lane virtual simdgroup:
    // sg_lane = subgroup_invocation & 31 (bits b4 b3 b2 b1 b0)
    // row = b4 b2 b1 = ((sg_lane >> 4) << 2) | ((sg_lane >> 1) & 3)
    // col_pair q = b3 b0 = (((sg_lane >> 3) & 1) << 1) | (sg_lane & 1), cols c0=2*q, c1=2*q+1.
void AirToNirLowerer::sgm_coords(nir_def *&sg_lane, nir_def *&r, nir_def *&c0, nir_def *&c1) {
    sg_lane = nir_iand_imm(&b_, nir_load_subgroup_invocation(&b_), 31);
    r = nir_ior(&b_, nir_ishl_imm(&b_, nir_ushr_imm(&b_, sg_lane, 4), 2),
                     nir_iand_imm(&b_, nir_ushr_imm(&b_, sg_lane, 1), 3));
    nir_def *q = nir_ior(&b_, nir_ishl_imm(&b_, nir_iand_imm(&b_, nir_ushr_imm(&b_, sg_lane, 3), 1), 1),
                              nir_iand_imm(&b_, sg_lane, 1));
    c0 = nir_ishl_imm(&b_, q, 1);
    c1 = nir_ior_imm(&b_, c0, 1);
}


bool AirToNirLowerer::get_vec_info(uint32_t tid, uint32_t &ncomp, uint32_t &bit_size, bool &is_fp) const {
    if (tid >= cur_mod_->types.size()) return false;
    if (is_simdgroup_matrix_type(tid)) {
        const AirType &t = cur_mod_->types[tid];
        const AirType &et = cur_mod_->types[t.elem_type];
        ncomp = 2u;
        bit_size = nir_bit_size_for_scalar(et);
        is_fp = is_fp_type(t.elem_type);
        return true;
    }
    if (is_simdgroup_event_ptr_type(tid)) {
        ncomp = 1u;
        bit_size = 64u;
        is_fp = false;
        return true;
    }
    const AirType &t = cur_mod_->types[tid];
    if (t.kind == TypeKind::Vector) {
        const bool valid_w = (t.count == 1 || t.count == 2 || t.count == 3 ||
                              t.count == 4 || t.count == 8 || t.count == 16);
        if (t.elem_type >= cur_mod_->types.size() || !valid_w) return false;
        const AirType &et = cur_mod_->types[t.elem_type];
        if (et.kind != TypeKind::Half && et.kind != TypeKind::Float &&
            et.kind != TypeKind::Double && et.kind != TypeKind::Integer &&
            !(bf16_lowering_enabled() && et.kind == TypeKind::BFloat16)) {
            return false;
        }
        ncomp = static_cast<uint32_t>(t.count);
        bit_size = nir_bit_size_for_scalar(et);
        is_fp = is_fp_type(t.elem_type);
        return true;
    }
    if (t.kind == TypeKind::Half || t.kind == TypeKind::Float ||
        t.kind == TypeKind::Double || t.kind == TypeKind::Integer ||
        (bf16_lowering_enabled() && t.kind == TypeKind::BFloat16)) {
        ncomp = 1;
        bit_size = nir_bit_size_for_scalar(t);
        is_fp = (t.kind != TypeKind::Integer);
        return true;
    }
    return false;
}


const struct glsl_type *AirToNirLowerer::glsl_type_for(uint32_t tid) const {
    uint32_t nc = 1, bs = 32;
    bool fp = false;
    if (!get_vec_info(tid, nc, bs, fp)) return glsl_uint_type();
    enum glsl_base_type base = GLSL_TYPE_UINT;
    if (fp) {
        base = (bs == 16) ? GLSL_TYPE_FLOAT16 : (bs == 64 ? GLSL_TYPE_DOUBLE : GLSL_TYPE_FLOAT);
    } else {
        if (bs == 1) base = GLSL_TYPE_BOOL;
        else if (bs == 8) base = GLSL_TYPE_UINT8;
        else if (bs == 16) base = GLSL_TYPE_UINT16;
        else if (bs == 64) base = GLSL_TYPE_UINT64;
        else base = GLSL_TYPE_UINT;
    }
    return glsl_vector_type(base, nc);
}


nir_alu_type AirToNirLowerer::nir_alu_type_for(uint32_t tid) const {
    uint32_t nc = 1, bs = 32;
    bool fp = false;
    if (!get_vec_info(tid, nc, bs, fp)) return nir_type_uint32;
    if (fp) return static_cast<nir_alu_type>(nir_type_float | bs);
    return static_cast<nir_alu_type>(nir_type_uint | bs);
}


nir_variable *AirToNirLowerer::create_temp_var(const struct glsl_type *gt, const char *prefix) {
    char name[64];
    std::snprintf(name, sizeof(name), "%s_%u", prefix, next_temp_id_++);
    return nir_local_variable_create(b_.impl, gt, name);
}


nir_def *AirToNirLowerer::effective_global_va(const PointerRef &p) {
    nir_def *base = p.global_va ? p.global_va : nir_imm_int64(&b_, 0);
    if (base->bit_size != 64) base = nir_u2u64(&b_, base);
    if (p.byte_offset) {
        uint64_t bo_c = 0;
        if (!eval_const_u64(p.byte_offset, bo_c) || bo_c != 0) {
            nir_def *off64 = (p.byte_offset->bit_size == 64)
                                 ? p.byte_offset
                                 : nir_i2i64(&b_, p.byte_offset);
            base = nir_iadd(&b_, base, off64);
        }
    }
    return base;
}


bool AirToNirLowerer::gfx_buf_va_table_env_enabled() {
    static const bool s_en = []() {
        const char *e = std::getenv("NM_AIR_ENABLE_GFX_BUF_VA_TABLE");
        return e && e[0] != '\0' && e[0] != '0';
    }();
    return s_en;
}


bool AirToNirLowerer::can_materialize_buffer_va(const PointerRef &p) const {
    if (p.kind == PtrKind::GlobalAddr) return true;
    const bool stage_ok = (entry_.stage == AirStage::Compute ||
                           opts_.enable_gfx_buf_va_table ||
                           gfx_buf_va_table_env_enabled());
    if (stage_ok &&
        (p.kind == PtrKind::DeviceBuffer || p.kind == PtrKind::ConstantBuffer ||
         p.kind == PtrKind::ArgumentBuffer) &&
        p.metal_index < 31u) {
        return true;
    }
    return false;
}


nir_def *AirToNirLowerer::materialize_buffer_va(const PointerRef &p) {
    if (p.kind == PtrKind::GlobalAddr) {
        return effective_global_va(p);
    }
    const bool stage_ok = (entry_.stage == AirStage::Compute ||
                           opts_.enable_gfx_buf_va_table ||
                           gfx_buf_va_table_env_enabled());
    if (stage_ok &&
        (p.kind == PtrKind::DeviceBuffer || p.kind == PtrKind::ConstantBuffer ||
         p.kind == PtrKind::ArgumentBuffer) &&
        p.metal_index < 31u) {
        if (!opts_.bindless) return nullptr;
        uses_buffer_va_table_ = true;
        meta_.uses_bindless = true;
        nir_def *tbl = make_bindless_handle(stage_desc_set(), 31u);
        nir_def *off = nir_imm_int(&b_, static_cast<int>(p.metal_index * 8u));
        struct _nir_load_ubo_indices idx{};
        idx.access = static_cast<enum gl_access_qualifier>(
            ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE);
        idx.align_mul = 8u;
        idx.align_offset = 0u;
        idx.range_base = 0u;
        idx.range = 256u;
        nir_def *pair = _nir_build_load_ubo(&b_, 2, 32, tbl, off, idx);
        nir_def *va = nir_pack_64_2x32(&b_, pair);
        if (p.byte_offset) {
            uint64_t bo_c = 0;
            if (!eval_const_u64(p.byte_offset, bo_c) || bo_c != 0) {
                nir_def *off64 = (p.byte_offset->bit_size == 64)
                                     ? p.byte_offset
                                     : nir_i2i64(&b_, p.byte_offset);
                va = nir_iadd(&b_, va, off64);
            }
        }
        return va;
    }
    return nullptr;
}


nir_def *AirToNirLowerer::materialize_ptr_ref_as_u64(const PointerRef &p, int depth) {
    if (depth > 16 || p.kind == PtrKind::Invalid || p.is_null_or_dead_const) {
        return nir_imm_int64(&b_, 0);
    }
    if (p.kind == PtrKind::GlobalAddr) {
        return effective_global_va(p);
    }
    if (p.kind == PtrKind::DeviceBuffer || p.kind == PtrKind::ConstantBuffer ||
        p.kind == PtrKind::ArgumentBuffer) {
        if (nir_def *va = materialize_buffer_va(p)) return va;
    }
    if (p.kind == PtrKind::Selected && p.sel_cond && p.sel_true && p.sel_false) {
        nir_def *tv = materialize_ptr_ref_as_u64(*p.sel_true, depth + 1);
        nir_def *fv = materialize_ptr_ref_as_u64(*p.sel_false, depth + 1);
        return nir_bcsel(&b_, p.sel_cond, tv, fv);
    }
    if (p.kind == PtrKind::Texture && (p.is_null_tex || p.null_tex_cond)) {
        nir_def *tagv = nir_imm_int64(&b_, 0);
        if (!p.is_null_tex) {
            const uint64_t tag = 0x10000ULL + (uint64_t)(uint8_t)p.kind;
            nir_def *base = nir_imm_int64(&b_, (int64_t)(tag << 32));
            nir_def *off = p.byte_offset
                ? (p.byte_offset->bit_size == 64 ? p.byte_offset : nir_u2u64(&b_, p.byte_offset))
                : nir_imm_int64(&b_, 0);
            tagv = nir_ior(&b_, base, off);
        }
        return p.null_tex_cond ? nir_bcsel(&b_, p.null_tex_cond, nir_imm_int64(&b_, 0), tagv) : tagv;
    }
    const uint64_t tag = 0x10000ULL + (uint64_t)(uint8_t)p.kind;
    nir_def *base = nir_imm_int64(&b_, (int64_t)(tag << 32));
    nir_def *off = p.byte_offset
        ? (p.byte_offset->bit_size == 64 ? p.byte_offset : nir_u2u64(&b_, p.byte_offset))
        : nir_imm_int64(&b_, 0);
    return nir_ior(&b_, base, off);
}


nir_def *AirToNirLowerer::materialize_ptr_as_u64(const AirVal &v) {
    if (!v.is_ptr) return nullptr;
    return materialize_ptr_ref_as_u64(v.ptr);
}


void AirToNirLowerer::unwrap_ssa_operand(AirVal &v, uint32_t expected_tid) {
    (void)expected_tid;
    while (!v.ssa && v.is_agg && v.agg.size() == 1u) {
        v = v.agg[0];
    }
    if (!v.ssa && v.is_ptr) {
        v.ssa = materialize_ptr_as_u64(v);
    }
}


nir_def *AirToNirLowerer::cast_sysval_to_type(nir_def *v, uint32_t dst_tid) {
    uint32_t nc = 1, bs = 32;
    bool fp = false;
    if (!get_vec_info(dst_tid, nc, bs, fp)) return v;
    nir_def *r = resize_vec(v, nc);
    if (!fp && r->bit_size != bs) {
        if (bs == 1) r = nir_i2b(&b_, r);
        else if (r->bit_size == 1) r = nir_b2iN(&b_, r, bs);
        else if (bs == 16) r = nir_u2u16(&b_, r);
        else if (bs == 8) r = nir_u2u8(&b_, r);
        else if (bs == 64) r = nir_u2u64(&b_, r);
        else r = nir_u2u32(&b_, r);
    } else if (fp && r->bit_size != bs) {
        r = (bs == 16) ? nir_f2f16(&b_, r) : nir_f2f32(&b_, r);
    }
    return r;
}


void AirToNirLowerer::record_binding(uint32_t kind, const AirArgMeta &arg, uint32_t desc_slot) {
    const uint64_t key = (static_cast<uint64_t>(kind) << 32) | desc_slot;
    if (!recorded_bindings_.insert(key).second) return;
    A830AirBinding b{};
    b.kind = kind;
    b.metal_index = arg.location_index;
    b.desc_set = stage_desc_set();
    b.desc_slot = desc_slot;
    b.access = arg.access ? arg.access : static_cast<uint32_t>(A830_AIR_ACCESS_READ);
    b.address_space = arg.address_space;
    b.tex_dim = arg.tex_dim;
    b.tex_array = arg.tex_array ? 1u : 0u;
    b.type_size = arg.type_size;
    b.buffer_size = arg.buffer_size;
    std::snprintf(b.name, sizeof(b.name), "%s", arg.arg_name.c_str());
    meta_.bindings.push_back(b);
}


bool AirToNirLowerer::bind_single_entry_arg(const AirArgMeta &arg,
                           uint32_t tid,
                           std::unordered_set<uint32_t> &explicit_frag_vars,
                           uint32_t &next_frag_var,
                           uint32_t &next_vert_attr,
                           AirVal &av) {
    auto alloc_frag_input_base = [&](uint32_t &out_base) -> bool {
        while (explicit_frag_vars.count(next_frag_var)) ++next_frag_var;
        if (next_frag_var >= 32u) {
            return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC,
                        "fragment shader exceeds 32 varying input slots");
        }
        out_base = next_frag_var++;
        b_.shader->num_inputs = std::max(b_.shader->num_inputs, out_base + 1u);
        return true;
    };

    av = AirVal{};
    av.type_id = tid;

    if (arg.unused) {
        if (arg.kind == AirArgKind::Buffer || arg.kind == AirArgKind::Texture ||
            arg.kind == AirArgKind::Sampler || arg.kind == AirArgKind::ArgumentBuffer ||
            arg.kind == AirArgKind::VisibleFunctionTable) {
            uint32_t arr_cnt = 0, elem_tid = 0;
            bool wrapped = false;
            if (unwrap_resource_array_type(tid, arr_cnt, elem_tid, wrapped)) {
                AirVal arr_v;
                arr_v.type_id = wrapped ? cur_mod_->types[tid].fields[0] : tid;
                arr_v.is_agg = true;
                arr_v.agg.reserve(arr_cnt);
                for (uint32_t ei = 0; ei < arr_cnt; ++ei) {
                    AirVal ev;
                    ev.type_id = elem_tid;
                    ev.is_ptr = true;
                    ev.ptr.kind = PtrKind::PredicatedOff;
                    ev.ptr.is_null_tex = true;
                    if (arg.kind == AirArgKind::Texture) ev.ptr.null_tex_cond = nir_imm_true(&b_);
                    ev.ptr.pointee_tid = cur_mod_->types[elem_tid].elem_type;
                    ev.ptr.byte_offset = nir_imm_int(&b_, 0);
                    arr_v.agg.push_back(std::move(ev));
                }
                if (wrapped) {
                    av.is_agg = true;
                    av.agg.push_back(std::move(arr_v));
                } else {
                    av = std::move(arr_v);
                }
                return true;
            }
            av.is_ptr = true;
            av.ptr.kind = PtrKind::PredicatedOff;
            av.ptr.is_null_tex = true;
            if (arg.kind == AirArgKind::Texture) {
                av.ptr.null_tex_cond = nir_imm_true(&b_);
            }
            av.ptr.pointee_tid = (tid < cur_mod_->types.size() && cur_mod_->types[tid].kind == TypeKind::Pointer &&
                                  !cur_mod_->types[tid].is_opaque_ptr)
                                     ? cur_mod_->types[tid].elem_type
                                     : 0;
            av.ptr.byte_offset = nir_imm_int(&b_, 0);
        } else {
            av = make_zero_val(tid);
        }
        return true;
    }

    auto bind_resource_array_if_applicable = [&](bool &handled) -> bool {
        handled = false;
        if (arg.kind != AirArgKind::Texture && arg.kind != AirArgKind::Sampler && arg.kind != AirArgKind::Buffer) {
            return true;
        }
        // Case 1: By-value array<texture2d/sampler/buffer, N> ([N x ptr] or { [N x ptr] }).
        uint32_t arr_cnt = 0, elem_tid = 0;
        bool wrapped = false;
        if (unwrap_resource_array_type(tid, arr_cnt, elem_tid, wrapped)) {
            handled = true;
            AirVal arr_v;
            arr_v.type_id = wrapped ? cur_mod_->types[tid].fields[0] : tid;
            arr_v.is_agg = true;
            arr_v.agg.reserve(arr_cnt);
            for (uint32_t ei = 0; ei < arr_cnt; ++ei) {
                AirArgMeta elem_arg = arg;
                elem_arg.location_index = arg.location_index + ei;
                elem_arg.array_length = 1u;
                AirVal ev;
                if (!bind_single_entry_arg(elem_arg, elem_tid, explicit_frag_vars, next_frag_var, next_vert_attr, ev)) {
                    return false;
                }
                arr_v.agg.push_back(std::move(ev));
            }
            if (wrapped) {
                av.is_agg = true;
                av.agg.push_back(std::move(arr_v));
            } else {
                av = std::move(arr_v);
            }
            return true;
        }
        // Case 2: Pointer to texture/sampler array (e.g. [N x tex*]*, { [N x tex*] }*, or tex**).
        // (Buffer pointer-to-array is handled by local PtrKind::BufferArray below.)
        if ((arg.kind == AirArgKind::Texture || arg.kind == AirArgKind::Sampler) &&
            tid < cur_mod_->types.size() && cur_mod_->types[tid].kind == TypeKind::Pointer) {
            const bool is_opaque = cur_mod_->types[tid].is_opaque_ptr;
            const uint32_t ptid = is_opaque ? 0u : cur_mod_->types[tid].elem_type;
            uint32_t p_arr_cnt = 0, p_elem_tid = 0;
            bool p_wrapped = false;
            const bool pt_is_res_arr = !is_opaque && ptid != tid &&
                                       unwrap_resource_array_type(ptid, p_arr_cnt, p_elem_tid, p_wrapped);
            const bool pt_is_ptr = !is_opaque && ptid != tid && ptid < cur_mod_->types.size() &&
                                   cur_mod_->types[ptid].kind == TypeKind::Pointer;
            if (arg.array_length > 1u || pt_is_res_arr || pt_is_ptr) {
                handled = true;
                const uint32_t count = std::min<uint32_t>(
                    std::max(1u, arg.array_length > 1u ? arg.array_length : (p_arr_cnt > 0u ? p_arr_cnt : 1u)),
                    64u);
                AirArgMeta base_arg = arg;
                base_arg.array_length = 1u;
                const uint32_t leaf_tid = pt_is_res_arr ? p_elem_tid : (pt_is_ptr ? ptid : tid);
                if (!bind_single_entry_arg(base_arg, leaf_tid, explicit_frag_vars, next_frag_var, next_vert_attr, av)) {
                    return false;
                }
                av.type_id = tid;
                av.ptr.is_resource_array_ptr = true;
                av.ptr.array_length = count;
                av.ptr.pointee_tid = ptid;
                av.ptr.byte_offset = nir_imm_int(&b_, 0);
                for (uint32_t ei = 1u; ei < count; ++ei) {
                    AirArgMeta elem_arg = arg;
                    elem_arg.location_index = arg.location_index + ei;
                    elem_arg.array_length = 1u;
                    AirVal dummy_ev;
                    if (!bind_single_entry_arg(elem_arg, leaf_tid, explicit_frag_vars, next_frag_var, next_vert_attr, dummy_ev)) {
                        return false;
                    }
                }
            }
        }
        return true;
    };
    {
        bool arr_handled = false;
        if (!bind_resource_array_if_applicable(arr_handled)) return false;
        if (arr_handled) return true;
    }

    switch (arg.kind) {
        case AirArgKind::Buffer: {
            av.is_ptr = true;
            av.ptr.metal_index = arg.location_index;
            av.ptr.desc_slot = arg.location_index;
            av.ptr.buffer_size = arg.buffer_size;
            av.ptr.access = arg.access ? arg.access : static_cast<uint32_t>(A830_AIR_ACCESS_READ);
            av.ptr.address_space = arg.address_space;
            const bool is_opaque_buf_ptr = (tid < cur_mod_->types.size() && cur_mod_->types[tid].is_opaque_ptr);
            av.ptr.pointee_tid = (tid < cur_mod_->types.size() && cur_mod_->types[tid].kind == TypeKind::Pointer &&
                                  !is_opaque_buf_ptr)
                                     ? cur_mod_->types[tid].elem_type
                                     : 0;
            av.ptr.byte_offset = nir_imm_int(&b_, 0);
            const bool is_ptr_to_ptr =
                !is_opaque_buf_ptr &&
                (av.ptr.pointee_tid < cur_mod_->types.size() &&
                 cur_mod_->types[av.ptr.pointee_tid].kind == TypeKind::Pointer);
            const bool is_buf_array =
                (arg.address_space != 3) && is_ptr_to_ptr &&
                (arg.type_name.rfind("array_ref<", 0) == 0 ||
                 arg.array_length > 1u ||
                 arg.array_length_global_val_id != UINT32_MAX);
            if (is_buf_array) {
                if (arg.location_index >= 31u) {
                    return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE,
                                "buffer array base slot collides with internal VA table slot 31");
                }
                uint32_t max_end = 31u;
                for (const auto &other : entry_.inputs) {
                    if (other.kind != AirArgKind::Buffer || other.address_space == 3 ||
                        other.arg_index == arg.arg_index) {
                        continue;
                    }
                    if (other.fc_pred_global_val_id != UINT32_MAX) {
                        uint32_t pv = 1u;
                        if (eval_static_global_u32(other.fc_pred_global_val_id, pv) && pv == 0u) continue;
                    }
                    uint32_t o_loc = other.location_index;
                    if (other.location_index_global_val_id != UINT32_MAX) {
                        (void)eval_static_global_u32(other.location_index_global_val_id, o_loc);
                    }
                    if (o_loc > arg.location_index) {
                        max_end = std::min(max_end, o_loc);
                    }
                }
                const uint32_t max_len = (arg.location_index < max_end) ? (max_end - arg.location_index) : 1u;
                uint32_t eff_len = arg.array_length;
                if (eff_len == 0u) {
                    eff_len = std::min(max_len, 16u);
                } else if (eff_len == 1u && arg.type_name.rfind("array_ref<", 0) == 0 &&
                           arg.array_length_global_val_id == UINT32_MAX) {
                    eff_len = std::min(max_len, 16u);
                }
                eff_len = std::max(1u, std::min(eff_len, max_len));
                av.ptr.kind = PtrKind::BufferArray;
                av.ptr.array_length = eff_len;
                av.ptr.access = arg.access ? arg.access
                                           : static_cast<uint32_t>(A830_AIR_ACCESS_READ | A830_AIR_ACCESS_WRITE);
                for (uint32_t k = 0; k < eff_len; ++k) {
                    AirArgMeta sub_arg = arg;
                    sub_arg.location_index = arg.location_index + k;
                    sub_arg.array_length = 1u;
                    if (!opts_.bindless) {
                        b_.shader->info.num_ssbos = std::max(
                            b_.shader->info.num_ssbos,
                            static_cast<uint8_t>(sub_arg.location_index + 1));
                    }
                    record_binding(A830_AIR_BIND_BUFFER_DEVICE, sub_arg, sub_arg.location_index);
                }
            } else if (arg.address_space == 3) {
                av.ptr.kind = PtrKind::ThreadgroupBuffer;
                if (arg.buffer_size > 0u) {
                    av.ptr.shared_base = b_.shader->info.shared_size;
                    b_.shader->info.shared_size = (b_.shader->info.shared_size + arg.buffer_size + 15u) & ~15u;
                } else {
                    av.ptr.shared_base = 0u;
                    nir_load_const_instr *base_lc = nir_load_const_instr_create(b_.shader, 1, 32);
                    base_lc->value[0].u32 = 0u;
                    nir_builder_instr_insert(&b_, &base_lc->instr);
                    av.ptr.dyn_shared_base = &base_lc->def;
                    dyn_tg_base_lcs_.push_back(base_lc);
                }
                meta_.uses_shared_mem = true;
                record_binding(A830_AIR_BIND_BUFFER_THREADGROUP, arg, arg.location_index);
            } else if (arg.address_space == 2 && !(arg.access & A830_AIR_ACCESS_WRITE) &&
                       arg.buffer_size > 0u && arg.buffer_size <= 65536u) {
                av.ptr.kind = PtrKind::ConstantBuffer;
                if (!opts_.bindless) {
                    b_.shader->info.num_ubos = std::max(b_.shader->info.num_ubos,
                                                        static_cast<uint8_t>(arg.location_index + 1));
                }
                record_binding(A830_AIR_BIND_BUFFER_CONSTANT, arg, arg.location_index);
            } else {
                if (entry_.stage == AirStage::Compute && opts_.bindless &&
                    arg.location_index < 31u &&
                    ((opts_.global_addr_buffer_mask & (1u << arg.location_index)) != 0u)) {
                    PointerRef tmp{};
                    tmp.kind = PtrKind::DeviceBuffer;
                    tmp.metal_index = arg.location_index;
                    tmp.desc_slot = arg.location_index;
                    nir_def *va = materialize_buffer_va(tmp);
                    if (!va) return false;
                    av.ptr.kind = PtrKind::GlobalAddr;
                    av.ptr.metal_index = arg.location_index;
                    av.ptr.desc_slot = arg.location_index;
                    av.ptr.global_va = va;
                    av.ptr.byte_offset = nir_imm_int(&b_, 0);
                } else {
                    av.ptr.kind = PtrKind::DeviceBuffer;
                    if (!opts_.bindless) {
                        b_.shader->info.num_ssbos = std::max(b_.shader->info.num_ssbos,
                                                             static_cast<uint8_t>(arg.location_index + 1));
                    }
                }
                record_binding(A830_AIR_BIND_BUFFER_DEVICE, arg, arg.location_index);
            }
            if (tid < cur_mod_->types.size() && cur_mod_->types[tid].kind != TypeKind::Pointer) {
                PointerRef cb_ptr = av.ptr;
                av = AirVal{};
                av.type_id = tid;
                const uint32_t eff_align = arg.type_align ? arg.type_align : 4u;
                if (!lower_load(cb_ptr, tid, eff_align, av)) return false;
            }
            break;
        }
        case AirArgKind::Texture: {
            av.is_ptr = true;
            av.ptr.kind = PtrKind::Texture;
            av.ptr.metal_index = arg.location_index;
            av.ptr.desc_slot = 32u + arg.location_index;
            av.ptr.tex_dim = arg.tex_dim;
            av.ptr.tex_array = arg.tex_array;
            av.ptr.tex_depth = arg.tex_depth;
            av.ptr.access = arg.access ? arg.access : static_cast<uint32_t>(A830_AIR_ACCESS_READ);
            record_binding(A830_AIR_BIND_TEXTURE, arg, av.ptr.desc_slot);
            break;
        }
        case AirArgKind::Sampler: {
            av.is_ptr = true;
            av.ptr.kind = PtrKind::Sampler;
            av.ptr.metal_index = arg.location_index;
            av.ptr.desc_slot = 160u + arg.location_index;
            record_binding(A830_AIR_BIND_SAMPLER, arg, av.ptr.desc_slot);
            break;
        }
        case AirArgKind::ArgumentBuffer: {
            av.is_ptr = true;
            av.ptr.kind = PtrKind::ArgumentBuffer;
            av.ptr.metal_index = arg.location_index;
            av.ptr.desc_slot = arg.location_index;
            av.ptr.buffer_size = arg.buffer_size;
            av.ptr.access = arg.access ? arg.access : static_cast<uint32_t>(A830_AIR_ACCESS_READ);
            av.ptr.address_space = arg.address_space;
            av.ptr.pointee_tid = (tid < cur_mod_->types.size() && cur_mod_->types[tid].kind == TypeKind::Pointer)
                                     ? cur_mod_->types[tid].elem_type
                                     : 0;
            av.ptr.argbuf_fields = std::make_shared<std::vector<AirArgBufField>>(arg.argbuf_fields);
            av.ptr.argbuf_name = arg.arg_name;
            av.ptr.byte_offset = nir_imm_int(&b_, 0);
            if (!opts_.bindless) {
                b_.shader->info.num_ubos = std::max(b_.shader->info.num_ubos,
                                                    static_cast<uint8_t>(arg.location_index + 1));
            }
            record_binding(A830_AIR_BIND_ARGUMENT_BUFFER, arg, arg.location_index);
            break;
        }
        case AirArgKind::VisibleFunctionTable: {
            av.is_ptr = true;
            av.ptr.kind = PtrKind::VisibleFuncTable;
            av.ptr.metal_index = arg.location_index;
            av.ptr.vft_location = arg.location_index;
            av.ptr.desc_slot = arg.location_index;
            av.ptr.byte_offset = nir_imm_int(&b_, 0);
            record_binding(A830_AIR_BIND_VISIBLE_FN_TABLE, arg, arg.location_index);
            break;
        }
        case AirArgKind::VertexId:
            av.ssa = cast_sysval_to_type(nir_load_vertex_id(&b_), tid);
            break;
        case AirArgKind::InstanceId:
            av.ssa = cast_sysval_to_type(nir_load_instance_id(&b_), tid);
            break;
        case AirArgKind::BaseVertex:
            av.ssa = cast_sysval_to_type(nir_load_base_vertex(&b_), tid);
            break;
        case AirArgKind::BaseInstance:
            av.ssa = cast_sysval_to_type(nir_load_base_instance(&b_), tid);
            break;
        case AirArgKind::Position:
            av.ssa = cast_sysval_to_type(nir_load_frag_coord(&b_), tid);
            break;
        case AirArgKind::FrontFacing:
            av.ssa = cast_sysval_to_type(nir_load_front_face(&b_, 1), tid);
            break;
        case AirArgKind::SampleId:
            av.ssa = cast_sysval_to_type(
                opts_.single_sample ? nir_imm_int(&b_, 0) : nir_load_sample_id(&b_), tid);
            break;
        case AirArgKind::SampleMask:
            av.ssa = cast_sysval_to_type(
                opts_.single_sample ? nir_imm_int(&b_, 1) : nir_load_sample_mask_in(&b_), tid);
            break;
        case AirArgKind::PointCoord: {
            uint32_t pbase = 0;
            if (!alloc_frag_input_base(pbase)) return false;
            struct _nir_load_barycentric_pixel_indices bidx{};
            bidx.interp_mode = INTERP_MODE_SMOOTH;
            nir_def *bary = _nir_build_load_barycentric_pixel(&b_, 32, bidx);
            struct _nir_load_interpolated_input_indices idx{};
            idx.base = static_cast<int>(pbase);
            idx.component = 0;
            idx.dest_type = nir_type_float32;
            idx.io_semantics.location = VARYING_SLOT_PNTC;
            idx.io_semantics.num_slots = 1;
            nir_def *pc = _nir_build_load_interpolated_input(&b_, 2, 32, bary, nir_imm_int(&b_, 0), idx);
            av.ssa = cast_sysval_to_type(pc, tid);
            break;
        }
        case AirArgKind::LayerId: {
            uint32_t lbase = 0;
            if (!alloc_frag_input_base(lbase)) return false;
            struct _nir_load_input_indices idx{};
            idx.base = static_cast<int>(lbase);
            idx.range = 1;
            idx.dest_type = nir_type_uint32;
            idx.io_semantics.location = VARYING_SLOT_LAYER;
            idx.io_semantics.num_slots = 1;
            av.ssa = cast_sysval_to_type(_nir_build_load_input(&b_, 1, 32, nir_imm_int(&b_, 0), idx), tid);
            break;
        }
        case AirArgKind::ViewportIndex: {
            uint32_t vbase = 0;
            if (!alloc_frag_input_base(vbase)) return false;
            struct _nir_load_input_indices idx{};
            idx.base = static_cast<int>(vbase);
            idx.range = 1;
            idx.dest_type = nir_type_uint32;
            idx.io_semantics.location = VARYING_SLOT_VIEWPORT;
            idx.io_semantics.num_slots = 1;
            av.ssa = cast_sysval_to_type(_nir_build_load_input(&b_, 1, 32, nir_imm_int(&b_, 0), idx), tid);
            break;
        }
        case AirArgKind::PrimitiveId: {
            if (entry_.stage == AirStage::Fragment) {
                // Freedreno ir3 expects Fragment PrimitiveId as a flat VPC varying input
                // (VARYING_SLOT_PRIMITIVE_ID, Mesa tu_shader.cc:248-251 / ir3_compiler_nir.c:5129)
                // so ir3 sets reads_primid, allocates a real VPC inloc (flat.b), and exposes
                // fs_primid_loc to pm4-a740 (VPC_PS_CNTL.primidloc + PC_PS_CNTL.primitiveiden).
                uint32_t pbase = 0;
                if (!alloc_frag_input_base(pbase)) return false;
                struct _nir_load_input_indices idx{};
                idx.base = static_cast<int>(pbase);
                idx.range = 1;
                idx.dest_type = nir_type_uint32;
                idx.io_semantics.location = VARYING_SLOT_PRIMITIVE_ID;
                idx.io_semantics.num_slots = 1;
                av.ssa = cast_sysval_to_type(_nir_build_load_input(&b_, 1, 32, nir_imm_int(&b_, 0), idx), tid);
            } else {
                av.ssa = cast_sysval_to_type(nir_load_primitive_id(&b_), tid);
            }
            break;
        }
        case AirArgKind::RenderTargetInput: {
            uint32_t nc = 4, bs = 32;
            bool fp = true;
            get_vec_info(tid, nc, bs, fp);
            const uint32_t rt_idx = arg.location_index & 7u;
            const uint32_t fb_slot = 192u + arg.location_index;
            meta_.fb_fetch_mask |= (1u << rt_idx);
            record_binding(A830_AIR_BIND_FRAMEBUFFER_FETCH, arg, fb_slot);
            nir_def *fc = nir_load_frag_coord(&b_);
            nir_def *px = nir_f2i32(&b_, nir_channels(&b_, fc, 0x3));
            const bool is_ms_fb = !opts_.single_sample &&
                                  (arg.tex_dim == 6u || arg.sample_interp ||
                                   (entry_.stage == AirStage::Fragment &&
                                    (opts_.raster_sample_count > 1u || opts_.local_size_override[0] > 1u)));
            // OPT-NM1 (Mesa Turnip tu_shader.cc:536): When bindless is active (all normal textures
            // use bindless handles), lower [[color(i)]] framebuffer fetch to non-bindless
            // SB6_FS_TEX slot i (0..7) so pm4-a740 can bind TILE6_2 @ GMEM_BASE in GMEM passes
            // (or Sysmem descriptors in Sysmem passes) via CP_LOAD_STATE6_FRAG +
            // SP_PS_TEXMEMOBJ_BASE without forcing SYSMEM or mutating bindless tables.
            nir_tex_instr *tex = nir_tex_instr_create(b_.shader, 2u);
            tex->op = is_ms_fb ? nir_texop_txf_ms : nir_texop_txf;
            tex->sampler_dim = is_ms_fb ? GLSL_SAMPLER_DIM_MS : GLSL_SAMPLER_DIM_2D;
            tex->coord_components = 2;
            tex->dest_type = fp ? static_cast<nir_alu_type>(nir_type_float | bs)
                                : static_cast<nir_alu_type>(nir_type_uint | bs);
            if (opts_.bindless) {
                tex->texture_index = rt_idx;
                tex->sampler_index = 0u;
                BITSET_SET(b_.shader->info.textures_used, rt_idx);
                BITSET_SET(b_.shader->info.textures_used_by_txf, rt_idx);
                if (b_.shader->info.num_textures < rt_idx + 1u) {
                    b_.shader->info.num_textures = rt_idx + 1u;
                }
            } else {
                tex->texture_index = fb_slot;
                tex->sampler_index = 0u;
            }
            unsigned si = 0;
            tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_coord, px);
            if (is_ms_fb) {
                tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_ms_index, nir_load_sample_id(&b_));
                b_.shader->info.fs.uses_sample_shading = true;
            } else {
                tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(&b_, 0));
            }
            nir_def_init(&tex->instr, &tex->def, 4, bs);
            nir_builder_instr_insert(&b_, &tex->instr);
            av.ssa = (nc < 4u) ? nir_channels(&b_, &tex->def, (1u << nc) - 1u) : &tex->def;
            break;
        }
        case AirArgKind::ThreadPosInGrid: {
            static const bool s_gid_imul32 = []() {
                const char *e = std::getenv("NM_AIR_GID_IMUL32");
                return e && e[0] == '1';
            }();
            nir_def *wgid = nir_load_workgroup_id(&b_);
            nir_def *wgs = nir_load_workgroup_size(&b_);
            nir_def *base = s_gid_imul32 ? nir_imul(&b_, wgid, wgs) : nir_umul24(&b_, wgid, wgs);
            nir_def *gid = nir_iadd(&b_, base, nir_load_local_invocation_id(&b_));
            av.ssa = cast_sysval_to_type(gid, tid);
            break;
        }
        case AirArgKind::ThreadPosInThreadgroup:
            av.ssa = cast_sysval_to_type(nir_load_local_invocation_id(&b_), tid);
            break;
        case AirArgKind::ThreadgroupPosInGrid:
            av.ssa = cast_sysval_to_type(nir_load_workgroup_id(&b_), tid);
            break;
        case AirArgKind::ThreadsPerThreadgroup:
            av.ssa = cast_sysval_to_type(nir_load_workgroup_size(&b_), tid);
            break;
        case AirArgKind::ThreadgroupsPerGrid:
            av.ssa = cast_sysval_to_type(nir_load_num_workgroups(&b_), tid);
            break;
        case AirArgKind::ThreadIndexInThreadgroup:
            av.ssa = cast_sysval_to_type(nir_load_local_invocation_index(&b_), tid);
            break;
        case AirArgKind::ThreadIndexInSimdgroup:
            meta_.uses_subgroups = true;
            av.ssa = cast_sysval_to_type(
                func_uses_sgm_ ? nir_iand_imm(&b_, nir_load_subgroup_invocation(&b_), 31)
                               : nir_load_subgroup_invocation(&b_),
                tid);
            break;
        case AirArgKind::SimdgroupIndexInThreadgroup:
            meta_.uses_subgroups = true;
            av.ssa = cast_sysval_to_type(
                func_uses_sgm_ ? nir_ushr_imm(&b_, nir_load_local_invocation_index(&b_), 5)
                               : nir_load_subgroup_id(&b_),
                tid);
            break;
        case AirArgKind::ThreadsPerSimdgroup:
            meta_.uses_subgroups = true;
            av.ssa = cast_sysval_to_type(
                func_uses_sgm_ ? nir_imm_int(&b_, 32)
                               : nir_load_subgroup_size(&b_),
                tid);
            break;
        case AirArgKind::SimdgroupsPerThreadgroup:
            meta_.uses_subgroups = true;
            if (func_uses_sgm_) {
                nir_def *wgs = nir_load_workgroup_size(&b_);
                nir_def *tot = nir_imul(&b_, nir_channel(&b_, wgs, 0),
                                        nir_imul(&b_, nir_channel(&b_, wgs, 1), nir_channel(&b_, wgs, 2)));
                av.ssa = cast_sysval_to_type(nir_ushr_imm(&b_, nir_iadd_imm(&b_, tot, 31), 5), tid);
            } else {
                av.ssa = cast_sysval_to_type(nir_load_num_subgroups(&b_), tid);
            }
            break;
        case AirArgKind::ThreadIndexInQuadgroup:
            meta_.uses_subgroups = true;
            av.ssa = cast_sysval_to_type(nir_iand_imm(&b_, nir_load_subgroup_invocation(&b_), 3), tid);
            break;
        case AirArgKind::QuadgroupIndexInThreadgroup:
            if (entry_.stage != AirStage::Compute) {
                return fail(A830_AIR_ERR_UNSUPPORTED_STAGE,
                            "air.quadgroup_index_in_threadgroup is only valid in compute shaders");
            }
            meta_.uses_subgroups = true;
            av.ssa = cast_sysval_to_type(nir_ushr_imm(&b_, nir_load_local_invocation_index(&b_), 2), tid);
            break;
        case AirArgKind::ThreadsPerQuadgroup:
            meta_.uses_subgroups = true;
            av.ssa = cast_sysval_to_type(nir_imm_int(&b_, 4), tid);
            break;
        case AirArgKind::QuadgroupsPerThreadgroup: {
            if (entry_.stage != AirStage::Compute) {
                return fail(A830_AIR_ERR_UNSUPPORTED_STAGE,
                            "air.quadgroups_per_threadgroup is only valid in compute shaders");
            }
            meta_.uses_subgroups = true;
            nir_def *wgs = nir_load_workgroup_size(&b_);
            nir_def *n = nir_imul(&b_, nir_imul(&b_, nir_channel(&b_, wgs, 0), nir_channel(&b_, wgs, 1)),
                                  nir_channel(&b_, wgs, 2));
            av.ssa = cast_sysval_to_type(nir_ushr_imm(&b_, nir_iadd_imm(&b_, n, 3), 2), tid);
            break;
        }
        case AirArgKind::GridSize: {
            nir_def *bg = nir_load_base_workgroup_id(&b_, 32);
            nir_def *nwg = nir_load_num_workgroups(&b_);
            nir_def *wgs = nir_load_workgroup_size(&b_);
            nir_def *uniform_grid = nir_imul(&b_, nwg, wgs);
            nir_def *grid_sz = nir_bcsel(&b_, nir_ine_imm(&b_, bg, 0), bg, uniform_grid);
            av.ssa = cast_sysval_to_type(grid_sz, tid);
            break;
        }
        case AirArgKind::AmplificationId:
            if (entry_.stage == AirStage::Compute) {
                return fail(A830_AIR_ERR_UNSUPPORTED_STAGE,
                            "air.amplification_id is not valid in compute shaders");
            }
            // NativeAdrenoMetalV2 exposes maxVertexAmplificationCount = 1 (single view).
            av.ssa = cast_sysval_to_type(nir_imm_int(&b_, 0), tid);
            break;
        case AirArgKind::AmplificationCount:
            if (entry_.stage == AirStage::Compute) {
                return fail(A830_AIR_ERR_UNSUPPORTED_STAGE,
                            "air.amplification_count is not valid in compute shaders");
            }
            // NativeAdrenoMetalV2 exposes maxVertexAmplificationCount = 1 (single view).
            av.ssa = cast_sysval_to_type(nir_imm_int(&b_, 1), tid);
            break;
        case AirArgKind::VertexInput: {
            uint32_t nc = 1, bs = 32;
            bool fp = false;
            get_vec_info(tid, nc, bs, fp);
            const uint32_t loc = arg.has_location_index ? arg.location_index : next_vert_attr;
            next_vert_attr = std::max(next_vert_attr, loc + 1);
            // On Adreno A6XX/A7XX, VFD_DEST_CNTL_INSTR has no HALF_PRECISION bit — VFD always
            // unpacks vertex attributes into 32-bit full registers (rN.c). Always load 32-bit
            // in NIR and narrow to the target AIR type afterwards (v8 / #403).
            const uint32_t load_bs = (bs < 32u) ? 32u : bs;
            const bool is_signed_int = !fp && (starts_with(arg.type_name, "char") ||
                                               starts_with(arg.type_name, "short") ||
                                               starts_with(arg.type_name, "int"));
            struct _nir_load_input_indices idx{};
            idx.base = static_cast<int>(loc);
            idx.range = 1;
            idx.component = 0;
            idx.dest_type = fp ? static_cast<nir_alu_type>(nir_type_float | load_bs)
                               : static_cast<nir_alu_type>((is_signed_int ? nir_type_int : nir_type_uint) | load_bs);
            idx.io_semantics.location = VERT_ATTRIB_GENERIC0 + loc;
            idx.io_semantics.num_slots = 1;
            nir_def *raw = _nir_build_load_input(&b_, nc, load_bs, nir_imm_int(&b_, 0), idx);
            if (bs < 32u) {
                if (fp) {
                    av.ssa = nir_f2f16(&b_, raw);
                } else if (bs == 1u) {
                    av.ssa = nir_ine_imm(&b_, raw, 0);
                } else {
                    av.ssa = is_signed_int ? nir_i2iN(&b_, raw, bs) : nir_u2uN(&b_, raw, bs);
                }
            } else {
                av.ssa = raw;
            }
            b_.shader->num_inputs = std::max(b_.shader->num_inputs, loc + 1);
            if (!arg.arg_name.empty()) {
                meta_.input_name_by_slot[VERT_ATTRIB_GENERIC0 + loc] = arg.arg_name;
            }
            break;
        }
        case AirArgKind::FragmentInput: {
            uint32_t loc = 0;
            uint32_t parsed_locn = 0;
            if (parse_user_locn_tag(arg.stage_io_tag, parsed_locn)) {
                if (parsed_locn >= 32u) {
                    return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC,
                                "fragment input varying location out of range: " + arg.stage_io_tag);
                }
                loc = parsed_locn;
            } else if (arg.has_location_index) {
                if (arg.location_index >= 32u) {
                    return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC,
                                "fragment input varying location out of range: " +
                                    std::to_string(arg.location_index));
                }
                loc = arg.location_index;
            } else {
                if (!alloc_frag_input_base(loc)) return false;
            }
            uint32_t nc = 1, bs = 32;
            bool fp = false;
            get_vec_info(tid, nc, bs, fp);
            const unsigned imode = (arg.interp == AirInterpMode::Flat)
                                       ? INTERP_MODE_FLAT
                                       : (arg.interp == AirInterpMode::NoPerspective
                                              ? INTERP_MODE_NOPERSPECTIVE
                                              : INTERP_MODE_SMOOTH);
            const uint32_t vslot = VARYING_SLOT_VAR0 + loc;
            meta_.input_interp_by_slot[vslot] =
                (imode == INTERP_MODE_FLAT) ? 1u : ((imode == INTERP_MODE_NOPERSPECTIVE) ? 2u : 0u);
            if (starts_with(arg.stage_io_tag, "user(") || starts_with(arg.stage_io_tag, "generated(")) {
                meta_.input_name_by_slot[vslot] = arg.stage_io_tag;
            }
            if (imode == INTERP_MODE_FLAT) {
                // On Adreno A6XX/A7XX, VPC always carries 32-bit values and flat.b cannot
                // downconvert f32->f16 (Mesa ir3_nir.c:1012-1018). Load flat <32-bit varyings
                // as 32-bit and narrow in NIR (v8 / #403).
                const uint32_t load_bs = (bs < 32u) ? 32u : bs;
                const bool is_signed_int = !fp && (starts_with(arg.type_name, "char") ||
                                                   starts_with(arg.type_name, "short") ||
                                                   starts_with(arg.type_name, "int"));
                struct _nir_load_input_indices idx{};
                idx.base = static_cast<int>(loc);
                idx.range = 1;
                idx.component = 0;
                idx.dest_type = fp ? static_cast<nir_alu_type>(nir_type_float | load_bs)
                                   : static_cast<nir_alu_type>((is_signed_int ? nir_type_int : nir_type_uint) | load_bs);
                idx.io_semantics.location = vslot;
                idx.io_semantics.num_slots = 1;
                nir_def *raw = _nir_build_load_input(&b_, nc, load_bs, nir_imm_int(&b_, 0), idx);
                if (bs < 32u) {
                    if (fp) {
                        av.ssa = nir_f2f16(&b_, raw);
                    } else if (bs == 1u) {
                        av.ssa = nir_ine_imm(&b_, raw, 0);
                    } else {
                        av.ssa = is_signed_int ? nir_i2iN(&b_, raw, bs) : nir_u2uN(&b_, raw, bs);
                    }
                } else {
                    av.ssa = raw;
                }
            } else {
                nir_def *bary = nullptr;
                if (arg.sample_interp) {
                    struct _nir_load_barycentric_sample_indices bi{};
                    bi.interp_mode = imode;
                    bary = _nir_build_load_barycentric_sample(&b_, 32, bi);
                } else if (arg.centroid_interp) {
                    struct _nir_load_barycentric_centroid_indices bi{};
                    bi.interp_mode = imode;
                    bary = _nir_build_load_barycentric_centroid(&b_, 32, bi);
                } else {
                    struct _nir_load_barycentric_pixel_indices bi{};
                    bi.interp_mode = imode;
                    bary = _nir_build_load_barycentric_pixel(&b_, 32, bi);
                }
                struct _nir_load_interpolated_input_indices idx{};
                idx.base = static_cast<int>(loc);
                idx.component = 0;
                idx.dest_type = nir_alu_type_for(tid);
                idx.io_semantics.location = vslot;
                idx.io_semantics.num_slots = 1;
                av.ssa = _nir_build_load_interpolated_input(&b_, nc, bs, bary, nir_imm_int(&b_, 0), idx);
            }
            b_.shader->num_inputs = std::max(b_.shader->num_inputs, loc + 1);
            break;
        }
        case AirArgKind::Imageblock: {
            if (entry_.stage != AirStage::Compute) {
                return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC,
                            "unsupported AIR imageblock argument in non-compute stage (" + arg.arg_name + ")");
            }
            if (arg.imageblock_implicit) {
                return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC,
                            "implicit air.imageblock in compute shader unsupported (" + arg.arg_name + ")");
            }
            if (has_imageblock_) {
                return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC,
                            "multiple air.imageblock inputs unsupported (" + arg.arg_name + ")");
            }
            const uint32_t data_sz = arg.imageblock_data_size ? arg.imageblock_data_size : arg.type_size;
            if (data_sz == 0u || data_sz > 32768u) {
                return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC,
                            "air.imageblock_data_size out of range (" + std::to_string(data_sz) + ")");
            }
            has_imageblock_ = true;
            imgblk_data_size_ = data_sz;
            meta_.uses_shared_mem = true;
            if (opts_.bindless) {
                uses_buffer_va_table_ = true;
                meta_.uses_bindless = true;
            }
            A830AirBinding ibb{};
            ibb.kind = A830_AIR_BIND_IMAGEBLOCK;
            ibb.metal_index = arg.arg_index;
            ibb.desc_set = stage_desc_set();
            ibb.desc_slot = 31u;
            ibb.access = arg.access ? arg.access : static_cast<uint32_t>(A830_AIR_ACCESS_READ | A830_AIR_ACCESS_WRITE);
            ibb.address_space = 3u;
            ibb.type_size = data_sz;
            ibb.buffer_size = data_sz;
            std::snprintf(ibb.name, sizeof(ibb.name), "%s",
                          arg.arg_name.empty() ? "imgBlk" : arg.arg_name.c_str());
            meta_.bindings.push_back(ibb);

            av.is_ptr = true;
            av.ptr = PointerRef{};
            av.ptr.kind = PtrKind::Imageblock;
            av.ptr.buffer_size = data_sz;
            av.ptr.address_space = 3u;
            av.ptr.byte_offset = nir_imm_int(&b_, 0);
            break;
        }
        default:
            return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC,
                        "unsupported AIR entry argument metadata for arg " +
                            std::to_string(arg.arg_index) + " (" + arg.arg_name + ")");
    }
    return true;
}


bool AirToNirLowerer::bind_entry_args(const AirFunction &fn, std::unordered_map<uint32_t, AirVal> &vals) {
    uint32_t next_frag_var = 0;
    uint32_t next_vert_attr = 0;
    std::unordered_set<uint32_t> explicit_frag_vars;
    for (const auto &raw_a : entry_.inputs) {
        if (raw_a.kind != AirArgKind::FragmentInput || raw_a.unused) continue;
        if (raw_a.fc_pred_global_val_id != UINT32_MAX) {
            uint32_t pv = 1;
            if (eval_static_global_u32(raw_a.fc_pred_global_val_id, pv) && pv == 0u) continue;
        }
        uint32_t locn = 0;
        if (parse_user_locn_tag(raw_a.stage_io_tag, locn)) {
            explicit_frag_vars.insert(locn);
        } else if (raw_a.has_location_index) {
            uint32_t lv = raw_a.location_index;
            if (raw_a.location_index_global_val_id != UINT32_MAX) {
                (void)eval_static_global_u32(raw_a.location_index_global_val_id, lv);
            }
            explicit_frag_vars.insert(lv);
        }
    }

    for (const auto &raw_arg : entry_.inputs) {
        if (raw_arg.arg_index >= fn.arg_value_ids.size()) continue;
        AirArgMeta arg = raw_arg;
        if (arg.fc_pred_global_val_id != UINT32_MAX) {
            uint32_t pv = 1;
            if (eval_static_global_u32(arg.fc_pred_global_val_id, pv) && pv == 0u) {
                arg.unused = true;
            }
        }
        if (arg.location_index_global_val_id != UINT32_MAX) {
            uint32_t lv = 0;
            if (eval_static_global_u32(arg.location_index_global_val_id, lv)) {
                arg.location_index = lv;
                arg.has_location_index = true;
            }
        }
        if (arg.array_length_global_val_id != UINT32_MAX) {
            uint32_t al = 1;
            if (eval_static_global_u32(arg.array_length_global_val_id, al)) {
                arg.array_length = std::max(1u, al);
            } else {
                arg.array_length = 0u;
            }
        }

        const uint32_t vid = fn.arg_value_ids[arg.arg_index];
        const uint32_t tid = fn.arg_type_ids[arg.arg_index];
        AirVal av;
        if (!bind_single_entry_arg(arg, tid, explicit_frag_vars, next_frag_var, next_vert_attr, av)) {
            return false;
        }
        vals[vid] = std::move(av);
    }
    return true;
}

#endif // A830_AIR_HAS_MESA

} // namespace a830::air
