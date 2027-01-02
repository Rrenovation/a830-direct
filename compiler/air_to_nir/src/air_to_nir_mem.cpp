// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "air_to_nir_internal.hpp"

namespace a830::air {

#ifdef A830_AIR_HAS_MESA


AirVal AirToNirLowerer::make_zero_val(uint32_t tid) {
    if (!bf16_lowering_enabled() && type_uses_bfloat(tid)) {
        fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "unsupported LLVM bfloat type (BF16 lowering not implemented)");
        return AirVal{};
    }
    AirVal av;
    av.type_id = tid;
    if (tid >= cur_mod_->types.size()) {
        av.ssa = nir_imm_int(&b_, 0);
        return av;
    }
    const AirType &t = cur_mod_->types[tid];
    if (t.kind == TypeKind::Struct) {
        av.is_agg = true;
        av.agg.reserve(t.fields.size());
        for (uint32_t f : t.fields) av.agg.push_back(make_zero_val(f));
        return av;
    }
    if (t.kind == TypeKind::Array) {
        av.is_agg = true;
        const size_t n = std::min<size_t>(static_cast<size_t>(t.count), 256);
        av.agg.reserve(n);
        for (size_t i = 0; i < n; ++i) av.agg.push_back(make_zero_val(t.elem_type));
        return av;
    }
    if (is_simdgroup_event_ptr_type(tid)) {
        av.ssa = nir_imm_int64(&b_, 0);
        return av;
    }
    if (t.kind == TypeKind::Pointer) {
        av.is_ptr = true;
        av.ptr.kind = PtrKind::Invalid;
        av.ptr.is_null_or_dead_const = true;
        av.ptr.pointee_tid = t.elem_type;
        av.ptr.byte_offset = nir_imm_int(&b_, 0);
        return av;
    }
    uint32_t nc = 1, bs = 32;
    bool fp = false;
    get_vec_info(tid, nc, bs, fp);
    av.ssa = nir_imm_zero(&b_, nc, bs);
    return av;
}


nir_def *AirToNirLowerer::make_scalar_const_float(uint32_t tid, uint64_t raw_bits) {
    const AirType &t = cur_mod_->types[tid];
    if (t.kind == TypeKind::BFloat16) {
        if (!bf16_lowering_enabled()) {
            fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "unsupported LLVM bfloat type (BF16 lowering not implemented)");
            return nullptr;
        }
        return nir_imm_intN_t(&b_, raw_bits & 0xFFFFu, 16);
    }
    if (t.kind == TypeKind::Half) {
        const uint16_t h = static_cast<uint16_t>(raw_bits & 0xFFFFu);
        if (opts_.allow_fp16) return nir_imm_intN_t(&b_, h, 16);
        float f = fp16_bits_to_float32(h);
        return nir_imm_float(&b_, f);
    }
    if (t.kind == TypeKind::Double) {
        double d = 0.0;
        std::memcpy(&d, &raw_bits, 8);
        return nir_imm_double(&b_, d);
    }
    const uint32_t u = static_cast<uint32_t>(raw_bits & 0xFFFFFFFFu);
    return nir_imm_int(&b_, static_cast<int>(u));
}


AirVal AirToNirLowerer::materialize_constant(const AirFunction &fn, const AirConstant &c) {
    AirVal av;
    av.type_id = c.type_id;
    if (c.kind == ValueKind::ConstNull) {
        AirVal zv = make_zero_val(c.type_id);
        if (zv.is_ptr) zv.ptr.is_null_or_dead_const = true;
        return zv;
    }
    if (c.kind == ValueKind::ConstUndef || c.kind == ValueKind::ConstPoison) {
        const AirType &t = cur_mod_->types[c.type_id];
        if (t.kind == TypeKind::Struct || t.kind == TypeKind::Array ||
            (t.kind == TypeKind::Pointer && !is_simdgroup_event_ptr_type(c.type_id))) {
            AirVal zv = make_zero_val(c.type_id);
            if (zv.is_ptr) zv.ptr.is_null_or_dead_const = true;
            return zv;
        }
        uint32_t nc = 1, bs = 32;
        bool fp = false;
        get_vec_info(c.type_id, nc, bs, fp);
        av.ssa = nir_imm_zero(&b_, nc, bs);
        return av;
    }
    if (c.kind == ValueKind::ConstInt) {
        const uint32_t bs = nir_bit_size_for_scalar(cur_mod_->types[c.type_id]);
        if (bs == 1) av.ssa = nir_imm_bool(&b_, (c.int_val & 1u) != 0);
        else av.ssa = nir_imm_intN_t(&b_, c.int_val, bs);
        return av;
    }
    if (c.kind == ValueKind::ConstFloat) {
        av.ssa = make_scalar_const_float(c.type_id, c.int_val);
        return av;
    }
    if (!bf16_lowering_enabled() && type_uses_bfloat(c.type_id)) {
        (void)fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "unsupported LLVM bfloat constant (BF16 lowering not implemented)");
        return av;
    }
    if (c.kind == ValueKind::ConstDataSeq) {
        const AirType &t = cur_mod_->types[c.type_id];
        if (t.kind == TypeKind::Vector && t.count > 0 && t.count <= 16) {
            const AirType &et = cur_mod_->types[t.elem_type];
            nir_def *lanes[16];
            for (size_t i = 0; i < t.count; ++i) {
                const uint64_t dv = i < c.data.size() ? c.data[i] : 0;
                if (is_fp_type(t.elem_type)) {
                    lanes[i] = make_scalar_const_float(t.elem_type, dv);
                } else {
                    const uint32_t bs = nir_bit_size_for_scalar(et);
                    lanes[i] = (bs == 1) ? nir_imm_bool(&b_, (dv & 1u) != 0)
                                         : nir_imm_intN_t(&b_, dv, bs);
                }
            }
            av.ssa = nir_vec(&b_, lanes, static_cast<unsigned>(t.count));
            return av;
        }
        if (t.kind == TypeKind::Array) {
            av.is_agg = true;
            for (uint64_t dv : c.data) {
                AirVal ev;
                ev.type_id = t.elem_type;
                if (is_fp_type(t.elem_type)) ev.ssa = make_scalar_const_float(t.elem_type, dv);
                else ev.ssa = nir_imm_intN_t(&b_, dv, nir_bit_size_for_scalar(cur_mod_->types[t.elem_type]));
                av.agg.push_back(std::move(ev));
            }
            return av;
        }
    }
    if (c.kind == ValueKind::ConstAggregate) {
        const AirType &t = cur_mod_->types[c.type_id];
        if (t.kind == TypeKind::Vector && t.count > 0 && t.count <= 16) {
            nir_def *lanes[16];
            for (size_t i = 0; i < t.count; ++i) {
                AirVal ev = get_val(fn, empty_map_, i < c.elems.size() ? c.elems[i] : 0);
                lanes[i] = ev.ssa ? nir_channel(&b_, ev.ssa, 0)
                                  : nir_imm_zero(&b_, 1, nir_bit_size_for_scalar(cur_mod_->types[t.elem_type]));
            }
            av.ssa = nir_vec(&b_, lanes, static_cast<unsigned>(t.count));
            return av;
        }
        av.is_agg = true;
        for (uint32_t eid : c.elems) {
            av.agg.push_back(get_val(fn, empty_map_, eid));
        }
        return av;
    }
    if (c.kind == ValueKind::ConstExprCast && !c.elems.empty()) {
        // Apple AIR folds GEP off a null constant/device pointer in dead/FC-guarded branches
        // (e.g. VideoToolbox VTMTSComputeFunction) into `inttoptr (i64 offset to ptr addrspace(2))`.
        if (c.opcode == 10u && c.type_id < cur_mod_->types.size() &&
            cur_mod_->types[c.type_id].kind == TypeKind::Pointer) {
            AirVal zv = make_zero_val(c.type_id);
            zv.ptr.is_null_or_dead_const = true;
            return zv;
        }
        AirVal src = get_val(fn, empty_map_, c.elems[0]);
        if (src.is_ptr) {
            src.type_id = c.type_id;
            if (c.type_id < cur_mod_->types.size() && cur_mod_->types[c.type_id].kind == TypeKind::Pointer) {
                src.ptr.pointee_tid = cur_mod_->types[c.type_id].elem_type;
            }
            return src;
        }
        AirVal dst;
        if (lower_cast_val(src, c.type_id, c.opcode, dst)) return dst;
    }
    if (c.kind == ValueKind::ConstExprGep && !c.elems.empty()) {
        AirVal base = get_val(fn, empty_map_, c.elems[0]);
        if (base.is_ptr) {
            uint32_t src_t = c.gep_src_type ? c.gep_src_type : base.ptr.pointee_tid;
            std::vector<uint32_t> idx_ids(c.elems.begin() + 1, c.elems.end());
            AirVal out_v;
            if (compute_gep(fn, empty_map_, base.ptr, src_t, idx_ids, c.type_id, out_v)) {
                return out_v;
            }
        }
    }
    return make_zero_val(c.type_id);
}


PointerRef AirToNirLowerer::materialize_global_ptr(uint32_t val_id, const AirGlobalVar &gv) {
    auto fc_it = cur_mod_->global_to_fc_index.find(val_id);
    if (fc_it != cur_mod_->global_to_fc_index.end()) {
        PointerRef pr;
        pr.kind = PtrKind::FuncConstGlobal;
        pr.fc_index = fc_it->second;
        pr.pointee_tid = gv.value_type_id;
        pr.byte_offset = nir_imm_int(&b_, 0);
        return pr;
    }
    const std::pair<const AirModule *, uint32_t> gkey{cur_mod_, val_id};
    if (auto it = const_global_ptrs_.find(gkey); it != const_global_ptrs_.end()) {
        PointerRef pr = it->second;
        pr.byte_offset = nir_imm_int(&b_, 0);
        return pr;
    }
    // Inline constexpr sampler global (@__air_sampler_state* from !air.sampler_states)
    auto sit = cur_mod_->inline_sampler_global_idx.find(val_id);
    const bool is_inline_smp = (sit != cur_mod_->inline_sampler_global_idx.end()) ||
                               starts_with(gv.name, "__air_sampler_state");
    if (is_inline_smp) {
        // Decode Apple AIR [2 x i64] constexpr sampler bitfield first, then deduplicate and
        // allocate dense stage-wide bindless slots [176..191] across main + linked/stitched modules
        // so separate AIR modules never collide on slot 176 or wrap modulo 16!
        uint64_t raw0 = 0x007bff0000080049ull, raw1 = 0;
        if (gv.init_val_id > 0) {
            const AirConstant *ic = cur_mod_->lookup_constant(nullptr, gv.init_val_id - 1u);
            if (ic) {
                std::vector<uint32_t> words(4, 0);
                flatten_const_to_words(*ic, words, 0);
                raw0 = static_cast<uint64_t>(words[0]) | (static_cast<uint64_t>(words[1]) << 32);
                raw1 = static_cast<uint64_t>(words[2]) | (static_cast<uint64_t>(words[3]) << 32);
            }
        }
        const std::pair<uint64_t, uint64_t> raw_key{raw0, raw1};
        uint32_t slot = 0;
        uint32_t stage_idx = 0;
        if (auto rkit = inline_sampler_slot_by_raw_.find(raw_key); rkit != inline_sampler_slot_by_raw_.end()) {
            slot = rkit->second;
            stage_idx = slot - 176u;
        } else {
            stage_idx = static_cast<uint32_t>(meta_.inline_samplers.size());
            if (stage_idx >= 16u) {
                fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC,
                     "shader exceeds 16 distinct inline constexpr sampler slots (176..191)");
                return PointerRef{};
            }
            slot = 176u + stage_idx;
            inline_sampler_slot_by_raw_[raw_key] = slot;

            A830AirInlineSamplerInfo si{};
            si.desc_slot = slot;
            si.desc_set = stage_desc_set();
            si.address_s = static_cast<uint32_t>(raw0 & 0x7u);
            si.address_t = static_cast<uint32_t>((raw0 >> 3) & 0x7u);
            si.address_r = static_cast<uint32_t>((raw0 >> 6) & 0x7u);
            si.mag_filter = static_cast<uint32_t>((raw0 >> 9) & 0x3u);
            si.min_filter = static_cast<uint32_t>((raw0 >> 11) & 0x3u);
            si.mip_filter = static_cast<uint32_t>((raw0 >> 13) & 0x3u);
            si.unnormalized_coords = static_cast<uint32_t>((raw0 >> 15) & 0x1u);
            si.compare_func = static_cast<uint32_t>((raw0 >> 16) & 0xFu);
            si.max_anisotropy = static_cast<uint32_t>(((raw0 >> 20) & 0xFu) + 1u);
            si.lod_min = fp16_bits_to_float32(static_cast<uint16_t>((raw0 >> 24) & 0xFFFFu));
            si.lod_max = fp16_bits_to_float32(static_cast<uint16_t>((raw0 >> 40) & 0xFFFFu));
            si.border_color = static_cast<uint32_t>((raw0 >> 56) & 0x3u);
            si.raw_state[0] = raw0;
            si.raw_state[1] = raw1;
            std::snprintf(si.global_name, sizeof(si.global_name), "%s", gv.name.c_str());
            meta_.inline_samplers.push_back(si);

            AirArgMeta fake_arg{};
            fake_arg.location_index = stage_idx;
            fake_arg.address_space = 2;
            fake_arg.arg_name = gv.name;
            record_binding(A830_AIR_BIND_INLINE_SAMPLER, fake_arg, slot);
        }

        PointerRef pr;
        pr.kind = PtrKind::InlineSampler;
        pr.metal_index = stage_idx;
        pr.desc_slot = slot;
        pr.pointee_tid = gv.value_type_id;
        pr.byte_offset = nir_imm_int(&b_, 0);

        const_global_ptrs_[gkey] = pr;
        return pr;
    }
    if (gv.addr_space == 3) {
        PointerRef pr;
        pr.kind = PtrKind::ThreadgroupBuffer;
        pr.shared_base = b_.shader->info.shared_size;
        const uint32_t sz = std::max(4u, cur_mod_->type_size_bytes(gv.value_type_id));
        b_.shader->info.shared_size = (b_.shader->info.shared_size + sz + 15u) & ~15u;
        meta_.uses_shared_mem = true;
        pr.pointee_tid = gv.value_type_id;
        pr.byte_offset = nir_imm_int(&b_, 0);
        const_global_ptrs_[gkey] = pr;
        return pr;
    }
    // Materialize constant global initializer into local temp array so nir_opt_large_constants lifts it!
    PointerRef pr;
    pr.kind = PtrKind::ConstGlobalData;
    pr.pointee_tid = gv.value_type_id;
    pr.byte_offset = nir_imm_int(&b_, 0);
    const uint32_t total_bytes = std::max(4u, cur_mod_->type_size_bytes(gv.value_type_id));
    const uint32_t nwords = (total_bytes + 3u) / 4u;
    nir_variable *var = create_temp_var(glsl_array_type(glsl_uint_type(), nwords, 0), "cglob");
    pr.local_var = var;
    pr.local_elem_stride = 4;
    std::vector<uint32_t> words(nwords, 0);
    if (gv.init_val_id > 0) {
        const AirConstant *ic = cur_mod_->lookup_constant(nullptr, gv.init_val_id - 1u);
        if (ic) {
            flatten_const_to_words(*ic, words, 0);
            nir_cursor saved = b_.cursor;
            b_.cursor = nir_before_impl(b_.impl);
            for (uint32_t wi = 0; wi < nwords; ++wi) {
                nir_deref_instr *d = nir_build_deref_array_imm(&b_, nir_build_deref_var(&b_, var), wi);
                nir_store_deref(&b_, d, nir_imm_int(&b_, static_cast<int>(words[wi])), 1);
            }
            b_.cursor = saved;
        }
    }
    const_global_shadow_[var] = std::move(words);
    const_global_ptrs_[gkey] = pr;
    return pr;
}


void AirToNirLowerer::flatten_const_to_words(const AirConstant &c, std::vector<uint32_t> &words, uint32_t byte_off) const {
    if (c.kind == ValueKind::ConstNull || c.kind == ValueKind::ConstUndef || c.kind == ValueKind::ConstPoison) {
        return;
    }
    auto write_bytes = [&](uint32_t off, const void *src, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            const uint32_t bidx = off + static_cast<uint32_t>(i);
            const uint32_t wi = bidx / 4u;
            const uint32_t sh = (bidx % 4u) * 8u;
            if (wi < words.size()) {
                const uint8_t byte = static_cast<const uint8_t *>(src)[i];
                words[wi] = (words[wi] & ~(0xFFu << sh)) | (static_cast<uint32_t>(byte) << sh);
            }
        }
    };
    const AirType &t = cur_mod_->types[c.type_id];
    if (c.kind == ValueKind::ConstInt || c.kind == ValueKind::ConstFloat) {
        const uint32_t sz = cur_mod_->type_size_bytes(c.type_id);
        write_bytes(byte_off, &c.int_val, std::min<size_t>(sz, 8));
    } else if (c.kind == ValueKind::ConstDataSeq) {
        const uint32_t esz = cur_mod_->type_size_bytes(t.elem_type);
        for (size_t i = 0; i < c.data.size(); ++i) {
            write_bytes(byte_off + static_cast<uint32_t>(i) * esz, &c.data[i], std::min<size_t>(esz, 8));
        }
    } else if (c.kind == ValueKind::ConstAggregate) {
        if (t.kind == TypeKind::Struct) {
            for (size_t i = 0; i < c.elems.size() && i < t.fields.size(); ++i) {
                const AirConstant *ec = cur_mod_->lookup_constant(nullptr, c.elems[i]);
                if (ec) flatten_const_to_words(*ec, words, byte_off + cur_mod_->struct_field_offset(c.type_id, static_cast<uint32_t>(i)));
            }
        } else {
            const uint32_t esz = cur_mod_->type_size_bytes(t.elem_type);
            for (size_t i = 0; i < c.elems.size(); ++i) {
                const AirConstant *ec = cur_mod_->lookup_constant(nullptr, c.elems[i]);
                if (ec) flatten_const_to_words(*ec, words, byte_off + static_cast<uint32_t>(i) * esz);
            }
        }
    }
}


AirVal AirToNirLowerer::get_val(const AirFunction &fn,
               const std::unordered_map<uint32_t, AirVal> &vals,
               uint32_t val_id) {
    if (auto it = vals.find(val_id); it != vals.end()) {
        return it->second;
    }
    if (const AirConstant *c = cur_mod_->lookup_constant(&fn, val_id)) {
        return materialize_constant(fn, *c);
    }
    if (const AirGlobalVar *gv = cur_mod_->lookup_global(val_id)) {
        AirVal av;
        av.is_ptr = true;
        av.type_id = gv->ptr_type_id;
        av.ptr = materialize_global_ptr(val_id, *gv);
        return av;
    }
    if (const AirFunction *f = cur_mod_->lookup_function(val_id)) {
        AirVal av;
        av.is_ptr = true;
        av.type_id = f->ptr_type_id;
        av.ptr.kind = PtrKind::FunctionRef;
        av.ptr.fn_ref_mod = cur_mod_;
        av.ptr.fn_ref = f;
        av.ptr.byte_offset = nir_imm_int(&b_, 0);
        return av;
    }
    return AirVal{};
}


nir_def *AirToNirLowerer::load_func_constant(uint32_t fc_index, uint32_t dst_tid, nir_def *byte_offset) {
    auto it = cur_func_constants_->find(fc_index);
    uint32_t nc = 1, bs = 32;
    bool fp = false;
    get_vec_info(dst_tid, nc, bs, fp);
    const uint32_t cnt = std::min<uint32_t>(nc, 4u);
    if (it == cur_func_constants_->end()) {
        return nir_imm_zero(&b_, cnt, bs);
    }
    const FuncConstBinding &fb = it->second;
    const uint32_t elem_tid =
        (dst_tid < cur_mod_->types.size() && cur_mod_->types[dst_tid].kind == TypeKind::Vector)
            ? cur_mod_->types[dst_tid].elem_type
            : dst_tid;
    const bool is_half_elem =
        (elem_tid < cur_mod_->types.size() && cur_mod_->types[elem_tid].kind == TypeKind::Half);
    const uint32_t src_elem_sz = (bs == 1u) ? 1u : (is_half_elem ? 2u : std::max<uint32_t>(1u, bs / 8u));
    const size_t valid_bytes =
        (fb.size > 0 && fb.size <= sizeof(fb.data)) ? static_cast<size_t>(fb.size) : sizeof(fb.data);

    auto load_lane_at = [&](size_t off) -> nir_def * {
        if (bs == 1u) {
            const bool bv = (off < valid_bytes) && (fb.data[off] != 0);
            return nir_imm_bool(&b_, bv);
        }
        uint64_t raw = 0;
        if (off + src_elem_sz <= valid_bytes) {
            std::memcpy(&raw, fb.data + off, std::min<size_t>(src_elem_sz, 8u));
        }
        if (fp && is_half_elem) {
            return make_scalar_const_float(elem_tid, raw);
        }
        return nir_imm_intN_t(&b_, raw, bs);
    };

    if (!byte_offset || nir_src_is_const(nir_src_for_ssa(byte_offset))) {
        const size_t base_off =
            byte_offset ? static_cast<size_t>(nir_src_as_uint(nir_src_for_ssa(byte_offset))) : 0u;
        nir_def *lanes[4];
        for (uint32_t i = 0; i < cnt; ++i) {
            lanes[i] = load_lane_at(base_off + static_cast<size_t>(i) * src_elem_sz);
        }
        return (cnt == 1u) ? lanes[0] : nir_vec(&b_, lanes, cnt);
    }

    nir_def *off32 = as_u32(byte_offset);
    auto load_dyn_lane = [&](nir_def *lane_off) -> nir_def * {
        nir_def *acc = load_lane_at(0u);
        for (size_t off = src_elem_sz; off + src_elem_sz <= valid_bytes; off += src_elem_sz) {
            nir_def *eq = nir_ieq_imm(&b_, lane_off, static_cast<int>(off));
            acc = nir_bcsel(&b_, eq, load_lane_at(off), acc);
        }
        return acc;
    };
    nir_def *lanes[4];
    for (uint32_t i = 0; i < cnt; ++i) {
        nir_def *lo = (i == 0u) ? off32 : nir_iadd_imm(&b_, off32, static_cast<int>(i * src_elem_sz));
        lanes[i] = load_dyn_lane(lo);
    }
    return (cnt == 1u) ? lanes[0] : nir_vec(&b_, lanes, cnt);
}


bool AirToNirLowerer::compute_gep(const AirFunction &fn,
                 const std::unordered_map<uint32_t, AirVal> &vals,
                 const PointerRef &base,
                 uint32_t src_elem_tid,
                 const std::vector<uint32_t> &idx_val_ids,
                 uint32_t result_ptr_tid,
                 AirVal &out) {
    PointerRef pr = base;
    nir_def *off = pr.byte_offset ? pr.byte_offset : nir_imm_int(&b_, 0);
    uint32_t cur_tid = src_elem_tid;

    for (size_t i = 0; i < idx_val_ids.size(); ++i) {
        AirVal iv = get_val(fn, vals, idx_val_ids[i]);
        nir_def *idx32 = as_i32_sext(iv.ssa);
        if (i == 0) {
            const uint32_t stride = cur_mod_->type_size_bytes(cur_tid);
            if (stride > 0) {
                const AirConstant *ic = cur_mod_->lookup_constant(&fn, idx_val_ids[i]);
                if (ic && (ic->kind == ValueKind::ConstNull || (ic->kind == ValueKind::ConstInt && ic->int_val == 0))) {
                    // offset += 0
                } else if (ic && ic->kind == ValueKind::ConstInt) {
                    off = nir_iadd_imm(&b_, off, static_cast<int>(ic->int_val * stride));
                } else {
                    off = nir_iadd(&b_, off, nir_imul_imm(&b_, idx32, static_cast<int>(stride)));
                }
            }
        } else {
            if (cur_tid >= cur_mod_->types.size()) break;
            const AirType &ct = cur_mod_->types[cur_tid];
            if (ct.kind == TypeKind::Array) {
                const uint32_t esz = cur_mod_->type_size_bytes(ct.elem_type);
                const uint32_t eal = cur_mod_->type_align_bytes(ct.elem_type);
                const uint32_t stride = (eal > 1) ? ((esz + eal - 1u) & ~(eal - 1u)) : esz;
                off = nir_iadd(&b_, off, nir_imul_imm(&b_, idx32, static_cast<int>(stride)));
                cur_tid = ct.elem_type;
            } else if (ct.kind == TypeKind::Vector) {
                const uint32_t stride = cur_mod_->type_size_bytes(ct.elem_type);
                off = nir_iadd(&b_, off, nir_imul_imm(&b_, idx32, static_cast<int>(stride)));
                cur_tid = ct.elem_type;
            } else if (ct.kind == TypeKind::Struct) {
                const AirConstant *ic = cur_mod_->lookup_constant(&fn, idx_val_ids[i]);
                const uint32_t fi = (ic && ic->kind == ValueKind::ConstInt)
                                        ? static_cast<uint32_t>(ic->int_val)
                                        : 0;
                const uint32_t foff = cur_mod_->struct_field_offset(cur_tid, fi);
                if (foff > 0) off = nir_iadd_imm(&b_, off, static_cast<int>(foff));
                if (fi < ct.fields.size()) cur_tid = ct.fields[fi];
            }
        }
    }

    pr.byte_offset = off;
    pr.pointee_tid = cur_tid;
    out.is_ptr = true;
    out.type_id = result_ptr_tid;
    out.ptr = std::move(pr);
    return true;
}


nir_def *AirToNirLowerer::load_from_word_array(nir_variable *var, nir_def *byte_off, uint32_t dst_tid) {
    uint32_t nc = 1, bs = 32;
    bool fp = false;
    get_vec_info(dst_tid, nc, bs, fp);
    const uint32_t mem_bs = (cur_mod_->types[dst_tid].kind == TypeKind::Half ||
                             (cur_mod_->types[dst_tid].kind == TypeKind::Vector &&
                              cur_mod_->types[cur_mod_->types[dst_tid].elem_type].kind == TypeKind::Half))
                                ? 16u
                                : bs;
    const uint32_t elem_bytes = std::max(1u, mem_bs / 8u);
    nir_def *lanes[16];
    for (uint32_t i = 0; i < nc; ++i) {
        nir_def *bo = (i == 0) ? byte_off : nir_iadd_imm(&b_, byte_off, static_cast<int>(i * elem_bytes));
        nir_def *widx = nir_ushr_imm(&b_, bo, 2);
        nir_deref_instr *d = nir_build_deref_array(&b_, nir_build_deref_var(&b_, var), widx);
        nir_def *w = nir_load_deref(&b_, d);
        if (elem_bytes == 4) {
            lanes[i] = w;
        } else if (elem_bytes == 2) {
            nir_def *sh = nir_ishl_imm(&b_, nir_iand_imm(&b_, bo, 2), 3);
            nir_def *v16 = nir_u2u16(&b_, nir_ushr(&b_, w, sh));
            lanes[i] = (fp && bs == 32) ? nir_f2f32(&b_, v16) : v16;
        } else if (elem_bytes == 1) {
            nir_def *sh = nir_ishl_imm(&b_, nir_iand_imm(&b_, bo, 3), 3);
            nir_def *v8 = nir_u2u8(&b_, nir_ushr(&b_, w, sh));
            lanes[i] = (bs == 1) ? nir_i2b(&b_, v8) : v8;
        } else {
            nir_deref_instr *d1 = nir_build_deref_array(&b_, nir_build_deref_var(&b_, var), nir_iadd_imm(&b_, widx, 1));
            nir_def *w1 = nir_load_deref(&b_, d1);
            lanes[i] = nir_pack_64_2x32_split(&b_, w, w1);
        }
    }
    return (nc == 1) ? lanes[0] : nir_vec(&b_, lanes, nc);
}


void AirToNirLowerer::store_to_word_array(nir_variable *var, nir_def *byte_off, nir_def *val, uint32_t val_tid) {
    uint32_t nc = 1, bs = 32;
    bool fp = false;
    get_vec_info(val_tid, nc, bs, fp);
    const bool is_half = (cur_mod_->types[val_tid].kind == TypeKind::Half ||
                          (cur_mod_->types[val_tid].kind == TypeKind::Vector &&
                           cur_mod_->types[cur_mod_->types[val_tid].elem_type].kind == TypeKind::Half));
    const uint32_t mem_bs = is_half ? 16u : bs;
    const uint32_t elem_bytes = std::max(1u, mem_bs / 8u);
    for (uint32_t i = 0; i < nc; ++i) {
        nir_def *lane = nir_channel(&b_, val, i);
        nir_def *bo = (i == 0) ? byte_off : nir_iadd_imm(&b_, byte_off, static_cast<int>(i * elem_bytes));
        nir_def *widx = nir_ushr_imm(&b_, bo, 2);
        nir_deref_instr *d = nir_build_deref_array(&b_, nir_build_deref_var(&b_, var), widx);
        if (elem_bytes == 4) {
            nir_store_deref(&b_, d, lane, 1);
        } else if (elem_bytes == 2) {
            nir_def *v16 = (is_half && bs == 32) ? nir_f2f16(&b_, lane) : lane;
            nir_def *cur = nir_load_deref(&b_, d);
            nir_def *sh = nir_ishl_imm(&b_, nir_iand_imm(&b_, bo, 2), 3);
            nir_def *mask = nir_inot(&b_, nir_ishl(&b_, nir_imm_int(&b_, 0xFFFF), sh));
            nir_def *upd = nir_ior(&b_, nir_iand(&b_, cur, mask), nir_ishl(&b_, nir_u2u32(&b_, v16), sh));
            nir_store_deref(&b_, d, upd, 1);
        } else if (elem_bytes == 1) {
            nir_def *v32 = (bs == 1) ? nir_b2i32(&b_, lane) : nir_iand_imm(&b_, nir_u2u32(&b_, lane), 0xFF);
            nir_def *cur = nir_load_deref(&b_, d);
            nir_def *sh = nir_ishl_imm(&b_, nir_iand_imm(&b_, bo, 3), 3);
            nir_def *mask = nir_inot(&b_, nir_ishl(&b_, nir_imm_int(&b_, 0xFF), sh));
            nir_def *upd = nir_ior(&b_, nir_iand(&b_, cur, mask), nir_ishl(&b_, v32, sh));
            nir_store_deref(&b_, d, upd, 1);
        } else {
            nir_store_deref(&b_, d, nir_unpack_64_2x32_split_x(&b_, lane), 1);
            nir_deref_instr *d1 = nir_build_deref_array(&b_, nir_build_deref_var(&b_, var), nir_iadd_imm(&b_, widx, 1));
            nir_store_deref(&b_, d1, nir_unpack_64_2x32_split_y(&b_, lane), 1);
        }
    }
}


bool AirToNirLowerer::resolve_argbuf_ptr_field(const PointerRef &ab_ptr,
                              uint32_t byte_off,
                              uint32_t res_ptr_tid,
                              PointerRef &out_ptr,
                              bool record_meta) {
    if (!ab_ptr.argbuf_fields) return false;
    const AirArgBufField *hit = nullptr;
    uint32_t array_elem = 0;
    for (const auto &f : *ab_ptr.argbuf_fields) {
        const uint32_t min_span = std::max(1u, f.array_length) * 8u;
        const uint32_t span = std::max(min_span, f.byte_size);
        if (byte_off >= f.byte_offset && byte_off < f.byte_offset + span) {
            hit = &f;
            array_elem = (byte_off - f.byte_offset) / 8u;
            break;
        }
    }
    if (!hit) return false;
    const uint32_t field_id = hit->location_index + array_elem;
    // Adreno 740 bindless argument buffer table layout (descriptors_a740.h):
    //   slot = 256 + metal_index * 32 + field_id  (max 32 argbufs x 32 fields = 1024 slots, total 1280).
    // Reject out-of-range indices honestly instead of colliding with metal_index + 1!
    if (ab_ptr.metal_index >= 32u || field_id >= 32u) {
        if (record_meta) {
            return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC,
                        "argument buffer '" + ab_ptr.argbuf_name + "' slot out of A740 32-slot-per-argbuf range: buffer(" +
                            std::to_string(ab_ptr.metal_index) + ") id(" + std::to_string(field_id) + ")");
        }
        return false;
    }
    const uint32_t slot = 256u + ab_ptr.metal_index * 32u + field_id;
    out_ptr = PointerRef{};
    out_ptr.metal_index = field_id;
    out_ptr.desc_slot = slot;
    out_ptr.access = hit->access ? hit->access : static_cast<uint32_t>(A830_AIR_ACCESS_READ);
    out_ptr.address_space = hit->address_space;
    out_ptr.buffer_size = hit->buffer_size;
    out_ptr.pointee_tid = (res_ptr_tid < cur_mod_->types.size() && cur_mod_->types[res_ptr_tid].kind == TypeKind::Pointer)
                              ? cur_mod_->types[res_ptr_tid].elem_type
                              : 0;
    out_ptr.byte_offset = nir_imm_int(&b_, 0);

    AirArgMeta rec_arg{};
    rec_arg.location_index = field_id;
    rec_arg.address_space = hit->address_space;
    rec_arg.access = out_ptr.access;
    rec_arg.type_size = hit->type_size;
    rec_arg.buffer_size = hit->buffer_size;
    rec_arg.tex_dim = hit->tex_dim;
    rec_arg.tex_array = hit->tex_array;
    rec_arg.tex_depth = hit->tex_depth;
    rec_arg.arg_name = ab_ptr.argbuf_name.empty() ? hit->field_name : (ab_ptr.argbuf_name + "." + hit->field_name);

    if (hit->kind == AirArgKind::Buffer) {
        if (hit->address_space == 2 && !(out_ptr.access & A830_AIR_ACCESS_WRITE) &&
            hit->buffer_size > 0u && hit->buffer_size <= 65536u) {
            out_ptr.kind = PtrKind::ConstantBuffer;
            if (record_meta) record_binding(A830_AIR_BIND_BUFFER_CONSTANT, rec_arg, slot);
        } else {
            out_ptr.kind = PtrKind::DeviceBuffer;
            if (record_meta) record_binding(A830_AIR_BIND_BUFFER_DEVICE, rec_arg, slot);
        }
        return true;
    }
    if (hit->kind == AirArgKind::Texture) {
        out_ptr.kind = PtrKind::Texture;
        out_ptr.tex_dim = hit->tex_dim;
        out_ptr.tex_array = hit->tex_array;
        out_ptr.tex_depth = hit->tex_depth;
        if (record_meta) record_binding(A830_AIR_BIND_TEXTURE, rec_arg, slot);
        return true;
    }
    if (hit->kind == AirArgKind::Sampler) {
        out_ptr.kind = PtrKind::Sampler;
        if (record_meta) record_binding(A830_AIR_BIND_SAMPLER, rec_arg, slot);
        return true;
    }
    if (hit->kind == AirArgKind::VisibleFunctionTable) {
        out_ptr.kind = PtrKind::VisibleFuncTable;
        out_ptr.vft_location = field_id;
        if (record_meta) record_binding(A830_AIR_BIND_VISIBLE_FN_TABLE, rec_arg, slot);
        return true;
    }
    return false;
}


nir_def *AirToNirLowerer::try_fold_const_global_load(nir_variable *var, nir_def *byte_off, uint32_t res_tid) {
    auto it = const_global_shadow_.find(var);
    if (it == const_global_shadow_.end()) return nullptr;
    uint64_t bo = 0;
    if (!eval_const_u64(byte_off, bo)) return nullptr;
    uint32_t nc = 1, bs = 32;
    bool fp = false;
    if (!get_vec_info(res_tid, nc, bs, fp) || nc > 16) return nullptr;
    const bool is_half = (cur_mod_->types[res_tid].kind == TypeKind::Half ||
                          (cur_mod_->types[res_tid].kind == TypeKind::Vector &&
                           cur_mod_->types[cur_mod_->types[res_tid].elem_type].kind == TypeKind::Half));
    const uint32_t mem_bs = is_half ? 16u : bs;
    const uint32_t elem_bytes = std::max(1u, mem_bs / 8u);
    const auto &words = it->second;
    const uint64_t total_bytes = static_cast<uint64_t>(words.size()) * 4u;
    if (bo + static_cast<uint64_t>(nc) * elem_bytes > total_bytes) return nullptr;

    auto read_byte = [&](uint64_t pos) -> uint8_t {
        const uint32_t wi = static_cast<uint32_t>(pos / 4u);
        const uint32_t sh = static_cast<uint32_t>((pos % 4u) * 8u);
        return static_cast<uint8_t>((words[wi] >> sh) & 0xFFu);
    };
    nir_def *lanes[16];
    for (uint32_t ci = 0; ci < nc; ++ci) {
        uint64_t raw = 0;
        for (uint32_t bi = 0; bi < elem_bytes; ++bi) {
            raw |= static_cast<uint64_t>(read_byte(bo + ci * elem_bytes + bi)) << (bi * 8u);
        }
        if (bs == 1) {
            lanes[ci] = nir_imm_bool(&b_, (raw & 1u) != 0);
        } else if (is_half && bs == 32) {
            lanes[ci] = nir_imm_float(&b_, fp16_bits_to_float32(static_cast<uint16_t>(raw & 0xFFFFu)));
        } else {
            lanes[ci] = nir_imm_intN_t(&b_, raw, bs);
        }
    }
    return (nc == 1) ? lanes[0] : nir_vec(&b_, lanes, nc);
}


bool AirToNirLowerer::lower_load(const PointerRef &ptr, uint32_t res_tid, uint32_t align, AirVal &out) {
    if (!bf16_lowering_enabled() && type_uses_bfloat(res_tid)) {
        return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "unsupported LLVM bfloat type (BF16 lowering not implemented)");
    }
    out.type_id = res_tid;
    if (ptr.kind == PtrKind::PredicatedOff ||
        (ptr.kind == PtrKind::Invalid && ptr.is_null_or_dead_const)) {
        out = make_zero_val(res_tid);
        return true;
    }
    if (ptr.kind == PtrKind::FuncConstGlobal) {
        out.ssa = load_func_constant(ptr.fc_index, res_tid, ptr.byte_offset);
        return true;
    }
    if (ptr.kind == PtrKind::LocalAlloca && ptr.local_var &&
        res_tid < cur_mod_->types.size() && cur_mod_->types[res_tid].kind == TypeKind::Pointer &&
        !is_simdgroup_event_ptr_type(res_tid)) {
        nir_def *off = ptr.byte_offset ? ptr.byte_offset : nir_imm_int(&b_, 0);
        const uint32_t ptid = cur_mod_->types[res_tid].elem_type;
        auto vit = local_alloca_ptrs_.find(ptr.local_var);
        uint64_t bo = 0;
        if (eval_const_u64(off, bo)) {
            if (vit != local_alloca_ptrs_.end()) {
                auto oit = vit->second.find(bo);
                if (oit != vit->second.end()) {
                    const LocalPtrSlot &lps = oit->second;
                    if (lps.bases.empty()) {
                        out = make_zero_val(res_tid);
                        if (out.is_ptr) out.ptr.is_null_or_dead_const = true;
                        return true;
                    }
                    out.is_ptr = true;
                    out.ptr = load_local_ptr_slot(lps, ptid);
                    return true;
                }
            }
        } else if (vit != local_alloca_ptrs_.end() && !vit->second.empty()) {
            std::vector<std::pair<uint64_t, const LocalPtrSlot *>> all_slots;
            std::vector<std::pair<uint64_t, const LocalPtrSlot *>> matched_slots;
            all_slots.reserve(vit->second.size());
            matched_slots.reserve(vit->second.size());
            bool any_non_empty = false;
            bool any_matched_non_empty = false;
            for (const auto &[slot_off, lps] : vit->second) {
                if (!lps.bases.empty()) any_non_empty = true;
                all_slots.push_back({slot_off, &lps});
                bool slot_compat = lps.bases.empty();
                for (const auto &b : lps.bases) {
                    if (ptr_base_matches_result_ptr_type(b, res_tid)) {
                        slot_compat = true;
                        any_matched_non_empty = true;
                        break;
                    }
                }
                if (slot_compat) matched_slots.push_back({slot_off, &lps});
            }
            auto &slots = any_matched_non_empty ? matched_slots : all_slots;
            if (any_non_empty && !slots.empty()) {
                std::sort(slots.begin(), slots.end(),
                          [](const auto &a, const auto &b) { return a.first < b.first; });
                auto build_dyn_slot_tree = [&](auto &self, size_t lo, size_t hi) -> PointerRef {
                    if (lo + 1u >= hi) {
                        return load_local_ptr_slot(*slots[lo].second, ptid);
                    }
                    const size_t mid = lo + (hi - lo) / 2u;
                    nir_def *cond = (lo + 1u == mid)
                                        ? nir_ieq(&b_, off, nir_imm_intN_t(&b_, slots[lo].first, off->bit_size))
                                        : nir_ult(&b_, off, nir_imm_intN_t(&b_, slots[mid].first, off->bit_size));
                    PointerRef lhs = self(self, lo, mid);
                    PointerRef rhs = self(self, mid, hi);
                    return combine_selected_ptrs(cond, lhs, rhs, ptid);
                };
                out.is_ptr = true;
                out.ptr = build_dyn_slot_tree(build_dyn_slot_tree, 0u, slots.size());
                return true;
            }
        }
        if (opts_.tier2_argbuf && ptr.local_var && !ptr.local_is_scalar_or_vec) {
            nir_def *widx = nir_ushr_imm(&b_, off, 2);
            nir_def *w0 = nir_load_deref(&b_, nir_build_deref_array(&b_, nir_build_deref_var(&b_, ptr.local_var), widx));
            nir_def *w1 = nir_load_deref(&b_, nir_build_deref_array(&b_, nir_build_deref_var(&b_, ptr.local_var), nir_iadd_imm(&b_, widx, 1)));
            out.is_ptr = true;
            out.ptr = PointerRef{};
            out.ptr.kind = PtrKind::GlobalAddr;
            out.ptr.global_va = nir_pack_64_2x32_split(&b_, w0, w1);
            out.ptr.pointee_tid = ptid;
            out.ptr.byte_offset = nir_imm_int(&b_, 0);
            out.ptr.is_constant_space = (cur_mod_->types[res_tid].addr_space == 2u);
            return true;
        }
        out = make_zero_val(res_tid);
        return true;
    }
    // Handle struct & small array load by decomposing into element loads
    if (res_tid < cur_mod_->types.size() && cur_mod_->types[res_tid].kind == TypeKind::Struct) {
        out.is_agg = true;
        const AirType &st = cur_mod_->types[res_tid];
        for (uint32_t fi = 0; fi < st.fields.size(); ++fi) {
            PointerRef fp = ptr;
            const uint32_t foff = cur_mod_->struct_field_offset(res_tid, fi);
            if (foff > 0) {
                fp.byte_offset = fp.byte_offset ? nir_iadd_imm(&b_, fp.byte_offset, static_cast<int>(foff))
                                                : nir_imm_int(&b_, static_cast<int>(foff));
            }
            AirVal fv;
            if (!lower_load(fp, st.fields[fi], 1, fv)) return false;
            out.agg.push_back(std::move(fv));
        }
        return true;
    }
    if (res_tid < cur_mod_->types.size() && cur_mod_->types[res_tid].kind == TypeKind::Array &&
        cur_mod_->types[res_tid].count <= 64u) {
        out.is_agg = true;
        const AirType &at = cur_mod_->types[res_tid];
        const uint32_t esz = cur_mod_->type_size_bytes(at.elem_type);
        const uint32_t eal = cur_mod_->type_align_bytes(at.elem_type);
        const uint32_t stride = (eal > 1) ? ((esz + eal - 1u) & ~(eal - 1u)) : esz;
        for (uint32_t ei = 0; ei < static_cast<uint32_t>(at.count); ++ei) {
            PointerRef ep = ptr;
            if (ei * stride > 0) {
                ep.byte_offset = ep.byte_offset ? nir_iadd_imm(&b_, ep.byte_offset, static_cast<int>(ei * stride))
                                                : nir_imm_int(&b_, static_cast<int>(ei * stride));
            }
            AirVal ev;
            if (!lower_load(ep, at.elem_type, 1, ev)) return false;
            out.agg.push_back(std::move(ev));
        }
        return true;
    }
    // Handle loading a resource handle from a pointer-to-resource-array entry arg (e.g. array<texture2d, N>).
    if (ptr.is_resource_array_ptr &&
        (ptr.kind == PtrKind::Texture || ptr.kind == PtrKind::Sampler ||
         ptr.kind == PtrKind::DeviceBuffer || ptr.kind == PtrKind::ConstantBuffer) &&
        res_tid < cur_mod_->types.size()) {
        const AirType &rt = cur_mod_->types[res_tid];
        if (rt.kind == TypeKind::Pointer) {
            nir_def *off = ptr.byte_offset ? ptr.byte_offset : nir_imm_int(&b_, 0);
            out.is_ptr = true;
            out.ptr = resolve_resource_array_ptr_load(ptr, off, rt.elem_type);
            return true;
        }
        if (rt.kind == TypeKind::Integer && rt.bit_width == 64u) {
            // LLVM SROA / InstCombine scalarized 8-byte opaque handle copy (bitcast + load i64).
            nir_def *off = ptr.byte_offset ? ptr.byte_offset : nir_imm_int(&b_, 0);
            out.is_ptr = true;
            out.ptr = resolve_resource_array_ptr_load(ptr, off, 0u);
            out.ssa = nir_imm_int64(&b_, 1);
            return true;
        }
    }
    // Handle loading a resource pointer (device/constant buffer, texture, sampler, VFT) from an Argument Buffer!
    if (ptr.kind == PtrKind::Selected && ptr.sel_cond && ptr.sel_true && ptr.sel_false &&
        res_tid < cur_mod_->types.size() && cur_mod_->types[res_tid].kind == TypeKind::Pointer) {
        nir_def *off = ptr.byte_offset ? ptr.byte_offset : nir_imm_int(&b_, 0);
        bool bv = false;
        if (eval_const_bool(ptr.sel_cond, bv)) {
            PointerRef chosen = bv ? *ptr.sel_true : *ptr.sel_false;
            chosen.byte_offset = off;
            return lower_load(chosen, res_tid, align, out);
        }
        PointerRef tp = *ptr.sel_true;
        PointerRef fp_p = *ptr.sel_false;
        tp.byte_offset = off;
        fp_p.byte_offset = off;
        AirVal tv, fv;
        if (!lower_load(tp, res_tid, align, tv) || !lower_load(fp_p, res_tid, align, fv)) return false;
        if (!tv.is_ptr || !fv.is_ptr) return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "Selected pointer load yielded non-pointer");
        const uint32_t ptid = cur_mod_->types[res_tid].elem_type;
        out.is_ptr = true;
        out.ptr = combine_selected_ptrs(ptr.sel_cond, tv.ptr, fv.ptr, ptid);
        return true;
    }
    if (res_tid < cur_mod_->types.size() && cur_mod_->types[res_tid].kind == TypeKind::Pointer &&
        !is_simdgroup_event_ptr_type(res_tid)) {
        if (ptr.kind == PtrKind::BufferArray) {
            nir_def *off = ptr.byte_offset ? ptr.byte_offset : nir_imm_int(&b_, 0);
            const uint32_t ptid = cur_mod_->types[res_tid].elem_type;
            uint64_t bo = 0;
            if (eval_const_u64(off, bo)) {
                const uint32_t elem_idx = static_cast<uint32_t>(bo / 8u);
                const uint32_t slot = ptr.metal_index + elem_idx;
                if (elem_idx < ptr.array_length && slot < 31u) {
                    out.is_ptr = true;
                    out.ptr = PointerRef{};
                    out.ptr.kind = PtrKind::DeviceBuffer;
                    out.ptr.metal_index = slot;
                    out.ptr.desc_slot = slot;
                    out.ptr.access = ptr.access ? ptr.access
                                                : static_cast<uint32_t>(A830_AIR_ACCESS_READ | A830_AIR_ACCESS_WRITE);
                    out.ptr.pointee_tid = ptid;
                    out.ptr.byte_offset = nir_imm_int(&b_, 0);
                    return true;
                }
                out = make_zero_val(res_tid);
                return true;
            }
            const uint32_t n = std::min<uint32_t>(ptr.array_length, 31u - std::min<uint32_t>(ptr.metal_index, 31u));
            if (n == 0u) {
                out = make_zero_val(res_tid);
                return true;
            }
            std::vector<PointerRef> elems;
            elems.reserve(n);
            for (uint32_t k = 0; k < n; ++k) {
                PointerRef ep{};
                ep.kind = PtrKind::DeviceBuffer;
                ep.metal_index = ptr.metal_index + k;
                ep.desc_slot = ptr.metal_index + k;
                ep.access = ptr.access ? ptr.access
                                       : static_cast<uint32_t>(A830_AIR_ACCESS_READ | A830_AIR_ACCESS_WRITE);
                ep.pointee_tid = ptid;
                elems.push_back(std::move(ep));
            }
            nir_def *elem_idx = nir_ushr_imm(&b_, off, 3);
            out.is_ptr = true;
            out.ptr = build_selected_ptr_tree_rec(elems, 0u, elems.size(), elem_idx, nir_imm_int(&b_, 0), ptid);
            return true;
        }
        if (!opts_.tier2_argbuf && ptr.kind == PtrKind::ArgumentBuffer && ptr.argbuf_fields && !ptr.argbuf_fields->empty()) {
            nir_def *off = ptr.byte_offset ? ptr.byte_offset : nir_imm_int(&b_, 0);
            uint64_t bo = 0;
            if (eval_const_u64(off, bo)) {
                PointerRef resolved;
                if (resolve_argbuf_ptr_field(ptr, static_cast<uint32_t>(bo), res_tid, resolved, true)) {
                    out.is_ptr = true;
                    out.ptr = std::move(resolved);
                    return true;
                }
                if (status_ != A830_AIR_OK) return false;
            } else {
                const uint32_t ptid = cur_mod_->types[res_tid].elem_type;
                std::vector<std::pair<uint64_t, PointerRef>> cands;
                for (const auto &f : *ptr.argbuf_fields) {
                    if (f.kind == AirArgKind::Unknown) continue;
                    const uint32_t min_span = std::max(1u, f.array_length) * 8u;
                    const uint32_t span = std::max(min_span, f.byte_size);
                    for (uint32_t foff = f.byte_offset; foff + 8u <= f.byte_offset + span; foff += 8u) {
                        PointerRef resolved;
                        if (resolve_argbuf_ptr_field(ptr, foff, res_tid, resolved, false) &&
                            ptr_base_matches_result_ptr_type(resolved, res_tid)) {
                            if (!resolve_argbuf_ptr_field(ptr, foff, res_tid, resolved, true)) {
                                if (status_ != A830_AIR_OK) return false;
                                continue;
                            }
                            cands.push_back({foff, std::move(resolved)});
                        }
                    }
                }
                if (!cands.empty()) {
                    std::sort(cands.begin(), cands.end(),
                              [](const auto &a, const auto &b) { return a.first < b.first; });
                    auto build_ab_tree = [&](auto &self, size_t lo, size_t hi) -> PointerRef {
                        if (lo + 1u >= hi) return cands[lo].second;
                        const size_t mid = lo + (hi - lo) / 2u;
                        nir_def *cond = (lo + 1u == mid)
                                            ? nir_ieq(&b_, off, nir_imm_intN_t(&b_, cands[lo].first, off->bit_size))
                                            : nir_ult(&b_, off, nir_imm_intN_t(&b_, cands[mid].first, off->bit_size));
                        return combine_selected_ptrs(cond, self(self, lo, mid), self(self, mid, hi), ptid);
                    };
                    out.is_ptr = true;
                    out.ptr = build_ab_tree(build_ab_tree, 0u, cands.size());
                    return true;
                }
            }
        }
        // Tier 2 Argument Buffer / device pointer / descriptor-table load -> 64-bit GlobalAddr
        nir_def *va64 = nullptr;
        if (ptr.kind == PtrKind::GlobalAddr) {
            nir_def *addr = effective_global_va(ptr);
            struct _nir_load_global_indices gidx{};
            if (ptr.is_constant_space) {
                gidx.access = static_cast<enum gl_access_qualifier>(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
            }
            gidx.align_mul = std::max(8u, align);
            gidx.align_offset = 0;
            nir_def *pair = _nir_build_load_global(&b_, 2, 32, addr, gidx);
            va64 = nir_pack_64_2x32(&b_, pair);
        } else if (ptr.kind == PtrKind::ArgumentBuffer || ptr.kind == PtrKind::ConstantBuffer) {
            nir_def *off = ptr.byte_offset ? ptr.byte_offset : nir_imm_int(&b_, 0);
            nir_def *buf = opts_.bindless
                               ? make_bindless_handle(stage_desc_set(), ptr.desc_slot)
                               : nir_imm_int(&b_, static_cast<int>(ptr.metal_index));
            struct _nir_load_ubo_indices idx{};
            idx.access = (ptr.desc_slot < 256u)
                             ? static_cast<enum gl_access_qualifier>(
                                   ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE)
                             : static_cast<enum gl_access_qualifier>(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
            idx.align_mul = std::max(4u, align);
            idx.align_offset = 0;
            idx.range_base = 0;
            idx.range = ptr.buffer_size ? ptr.buffer_size : 65536u;
            nir_def *pair = _nir_build_load_ubo(&b_, 2, 32, buf, off, idx);
            va64 = nir_pack_64_2x32(&b_, pair);
        } else if (ptr.kind == PtrKind::DeviceBuffer) {
            nir_def *off = ptr.byte_offset ? ptr.byte_offset : nir_imm_int(&b_, 0);
            nir_def *buf = opts_.bindless
                               ? make_bindless_handle(stage_desc_set(), ptr.desc_slot)
                               : nir_imm_int(&b_, static_cast<int>(ptr.metal_index));
            struct _nir_load_ssbo_indices idx{};
            idx.align_mul = std::max(4u, align);
            idx.align_offset = 0;
            nir_def *pair = _nir_build_load_ssbo(&b_, 2, 32, buf, off, idx);
            va64 = nir_pack_64_2x32(&b_, pair);
        } else if (ptr.kind == PtrKind::ThreadgroupBuffer) {
            nir_def *off = ptr.byte_offset ? ptr.byte_offset : nir_imm_int(&b_, 0);
            nir_def *sh_off = threadgroup_offset(ptr, off);
            struct _nir_load_shared_indices idx{};
            idx.base = 0;
            idx.align_mul = std::max(4u, align);
            idx.align_offset = 0;
            nir_def *pair = _nir_build_load_shared(&b_, 2, 32, sh_off, idx);
            va64 = nir_pack_64_2x32(&b_, pair);
        }
        if (va64) {
            out.is_ptr = true;
            out.ptr = PointerRef{};
            out.ptr.kind = PtrKind::GlobalAddr;
            out.ptr.global_va = va64;
            out.ptr.pointee_tid = cur_mod_->types[res_tid].elem_type;
            out.ptr.byte_offset = nir_imm_int(&b_, 0);
            out.ptr.is_constant_space = (cur_mod_->types[res_tid].addr_space == 2u);
            return true;
        }
        if (ptr.kind == PtrKind::ArgumentBuffer) {
            return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE,
                        "argument buffer '" + ptr.argbuf_name + "' pointer load failed");
        }
    }

    uint32_t nc = 1, bs = 32;
    bool fp = false;
    if (!get_vec_info(res_tid, nc, bs, fp)) {
        return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "unsupported load result type");
    }
    const bool is_half_mem = (cur_mod_->types[res_tid].kind == TypeKind::Half ||
                              (cur_mod_->types[res_tid].kind == TypeKind::Vector &&
                               cur_mod_->types[cur_mod_->types[res_tid].elem_type].kind == TypeKind::Half));
    const uint32_t load_bs = (is_half_mem && !opts_.allow_fp16) ? 16u : (bs == 1 ? 8u : bs);
    const uint32_t eff_align = std::max(1u, align ? align : (load_bs / 8u));
    nir_def *off = ptr.byte_offset ? ptr.byte_offset : nir_imm_int(&b_, 0);

    if (ptr.kind == PtrKind::LocalAlloca) {
        if (ptr.local_is_scalar_or_vec && ptr.local_elem_tid == res_tid) {
            out.ssa = nir_load_var(&b_, ptr.local_var);
            return true;
        }
        if (ptr.local_is_typed_array && ptr.local_elem_tid == res_tid && ptr.local_elem_stride > 0) {
            nir_def *idx = nir_udiv_imm(&b_, off, ptr.local_elem_stride);
            nir_deref_instr *d = nir_build_deref_array(&b_, nir_build_deref_var(&b_, ptr.local_var), idx);
            out.ssa = nir_load_deref(&b_, d);
            return true;
        }
        if (!ptr.local_var || !glsl_type_is_array(ptr.local_var->type)) {
            return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "mismatched raw load from typed alloca");
        }
        out.ssa = load_from_word_array(ptr.local_var, off, res_tid);
        // Preserve pointer provenance across SROA/InstCombine i64 handle copies through LocalAlloca.
        if (res_tid < cur_mod_->types.size() && cur_mod_->types[res_tid].kind == TypeKind::Integer &&
            cur_mod_->types[res_tid].bit_width == 64u) {
            uint64_t bo = 0;
            if (eval_const_u64(off, bo)) {
                if (auto vit = local_alloca_ptrs_.find(ptr.local_var); vit != local_alloca_ptrs_.end()) {
                    if (auto oit = vit->second.find(bo); oit != vit->second.end() && !oit->second.bases.empty()) {
                        out.is_ptr = true;
                        out.ptr = load_local_ptr_slot(oit->second, 0u);
                    }
                }
            }
        }
        return true;
    }
    if (ptr.kind == PtrKind::ConstGlobalData) {
        if (nir_def *folded = try_fold_const_global_load(ptr.local_var, off, res_tid)) {
            out.ssa = folded;
            return true;
        }
        out.ssa = load_from_word_array(ptr.local_var, off, res_tid);
        return true;
    }
    if (ptr.kind == PtrKind::ConstantBuffer || ptr.kind == PtrKind::ArgumentBuffer) {
        nir_def *buf = opts_.bindless
                           ? make_bindless_handle(stage_desc_set(), ptr.desc_slot)
                           : nir_imm_int(&b_, static_cast<int>(ptr.metal_index));
        struct _nir_load_ubo_indices idx{};
        idx.access = (ptr.desc_slot < 256u)
                         ? static_cast<enum gl_access_qualifier>(
                               ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE)
                         : static_cast<enum gl_access_qualifier>(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
        idx.align_mul = eff_align;
        idx.align_offset = 0;
        idx.range_base = 0;
        idx.range = ptr.buffer_size ? ptr.buffer_size : 65536u;
        nir_def *v = _nir_build_load_ubo(&b_, nc, load_bs, buf, off, idx);
        if (is_half_mem && !opts_.allow_fp16) v = nir_f2f32(&b_, v);
        else if (bs == 1) v = nir_i2b(&b_, v);
        out.ssa = v;
        return true;
    }
    if (ptr.kind == PtrKind::GlobalAddr) {
        nir_def *addr = effective_global_va(ptr);
        const uint32_t elem_bytes = std::max(1u, load_bs / 8u);
        const enum gl_access_qualifier gacc = ptr.is_constant_space
            ? static_cast<enum gl_access_qualifier>(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER)
            : (!(ptr.access & A830_AIR_ACCESS_WRITE)
                   ? static_cast<enum gl_access_qualifier>(ACCESS_NON_WRITEABLE)
                   : static_cast<enum gl_access_qualifier>(0));
        nir_def *v = nullptr;
        if (nc <= 4u) {
            struct _nir_load_global_indices gidx{};
            gidx.access = gacc;
            gidx.align_mul = eff_align;
            gidx.align_offset = 0;
            v = _nir_build_load_global(&b_, nc, load_bs, addr, gidx);
        } else {
            nir_def *lanes[16];
            for (uint32_t ci = 0; ci < nc; ) {
                const uint32_t chunk = std::min(4u, nc - ci);
                nir_def *caddr = (ci == 0) ? addr : nir_iadd_imm(&b_, addr, static_cast<int64_t>(ci * elem_bytes));
                struct _nir_load_global_indices gidx{};
                gidx.access = gacc;
                gidx.align_mul = eff_align;
                gidx.align_offset = 0;
                nir_def *cv = _nir_build_load_global(&b_, chunk, load_bs, caddr, gidx);
                for (uint32_t k = 0; k < chunk; ++k) {
                    lanes[ci + k] = (chunk == 1) ? cv : nir_channel(&b_, cv, k);
                }
                ci += chunk;
            }
            v = nir_vec(&b_, lanes, nc);
        }
        if (is_half_mem && !opts_.allow_fp16) v = nir_f2f32(&b_, v);
        else if (bs == 1) v = nir_i2b(&b_, v);
        out.ssa = v;
        return true;
    }
    if (ptr.kind == PtrKind::DeviceBuffer) {
        static const bool sEnable8BitGlobalStore = []() {
            const char *e = std::getenv("NM_AIR_8BIT_GLOBAL_STORE");
            return !e || !e[0] || e[0] != '0';
        }();
        if (sEnable8BitGlobalStore &&
            entry_.stage == AirStage::Compute &&
            opts_.bindless &&
            (ptr.access & A830_AIR_ACCESS_WRITE) &&
            (load_bs < 16u || eff_align < 2u) &&
            can_materialize_buffer_va(ptr)) {
            if (nir_def *addr = materialize_buffer_va(ptr)) {
                const uint32_t elem_bytes = std::max(1u, load_bs / 8u);
                nir_def *v = nullptr;
                if (nc <= 4u) {
                    struct _nir_load_global_indices gidx{};
                    gidx.access = static_cast<enum gl_access_qualifier>(0);
                    gidx.align_mul = eff_align;
                    gidx.align_offset = 0;
                    v = _nir_build_load_global(&b_, nc, load_bs, addr, gidx);
                } else {
                    nir_def *lanes[16];
                    for (uint32_t ci = 0; ci < nc; ) {
                        const uint32_t chunk = std::min(4u, nc - ci);
                        nir_def *caddr = (ci == 0) ? addr : nir_iadd_imm(&b_, addr, static_cast<int64_t>(ci * elem_bytes));
                        struct _nir_load_global_indices gidx{};
                        gidx.access = static_cast<enum gl_access_qualifier>(0);
                        gidx.align_mul = eff_align;
                        gidx.align_offset = 0;
                        nir_def *cv = _nir_build_load_global(&b_, chunk, load_bs, caddr, gidx);
                        for (uint32_t k = 0; k < chunk; ++k) {
                            lanes[ci + k] = (chunk == 1) ? cv : nir_channel(&b_, cv, k);
                        }
                        ci += chunk;
                    }
                    v = nir_vec(&b_, lanes, nc);
                }
                if (is_half_mem && !opts_.allow_fp16) v = nir_f2f32(&b_, v);
                else if (bs == 1) v = nir_i2b(&b_, v);
                out.ssa = v;
                return true;
            }
        }
        nir_def *buf = opts_.bindless
                           ? make_bindless_handle(stage_desc_set(), ptr.desc_slot)
                           : nir_imm_int(&b_, static_cast<int>(ptr.metal_index));
        struct _nir_load_ssbo_indices idx{};
        if (ptr.address_space == 2u) {
            // MSL `constant` memory cannot change during the draw/dispatch, so the load may be
            // reordered (ir3 can then hoist uniform loads into the preamble and use isam.v).
            idx.access = static_cast<enum gl_access_qualifier>(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
        } else if (!(ptr.access & A830_AIR_ACCESS_WRITE)) {
            idx.access = ACCESS_NON_WRITEABLE;
        }
        idx.align_mul = eff_align;
        idx.align_offset = 0;
        nir_def *v = _nir_build_load_ssbo(&b_, nc, load_bs, buf, off, idx);
        if (is_half_mem && !opts_.allow_fp16) v = nir_f2f32(&b_, v);
        else if (bs == 1) v = nir_i2b(&b_, v);
        out.ssa = v;
        return true;
    }
    if (ptr.kind == PtrKind::ThreadgroupBuffer) {
        nir_def *sh_off = threadgroup_offset(ptr, off);
        struct _nir_load_shared_indices idx{};
        idx.base = 0;
        idx.align_mul = eff_align;
        idx.align_offset = 0;
        nir_def *v = _nir_build_load_shared(&b_, nc, load_bs, sh_off, idx);
        if (is_half_mem && !opts_.allow_fp16) v = nir_f2f32(&b_, v);
        else if (bs == 1) v = nir_i2b(&b_, v);
        out.ssa = v;
        return true;
    }
    if (ptr.kind == PtrKind::Selected && ptr.sel_cond && ptr.sel_true && ptr.sel_false) {
        bool bv = false;
        if (eval_const_bool(ptr.sel_cond, bv)) {
            PointerRef chosen = bv ? *ptr.sel_true : *ptr.sel_false;
            chosen.byte_offset = off;
            return lower_load(chosen, res_tid, align, out);
        }
        const bool t_dead = ptr_tree_is_dead_or_null(*ptr.sel_true);
        const bool f_dead = ptr_tree_is_dead_or_null(*ptr.sel_false);
        PointerRef tp = *ptr.sel_true;
        PointerRef fp_p = *ptr.sel_false;
        const bool t_ok = !t_dead && can_scalar_load_from_ptr(tp);
        const bool f_ok = !f_dead && can_scalar_load_from_ptr(fp_p);
        if (!t_ok && !f_ok) {
            // Fall through to honest failure below
        } else if (t_ok && !f_ok && !f_dead) {
            tp.byte_offset = off;
            return lower_load(tp, res_tid, align, out);
        } else if (f_ok && !t_ok && !t_dead) {
            fp_p.byte_offset = off;
            return lower_load(fp_p, res_tid, align, out);
        } else {
            nir_variable *tmp = create_temp_var(glsl_type_for(res_tid), "sel_ld");
            tp.byte_offset = off;
            fp_p.byte_offset = off;
            nir_if *nif = nir_push_if(&b_, ptr.sel_cond);
            AirVal tv = t_ok ? AirVal{} : make_zero_val(res_tid);
            if (t_ok && !lower_load(tp, res_tid, align, tv)) return false;
            if (tv.ssa) nir_store_var(&b_, tmp, tv.ssa, (1u << tv.ssa->num_components) - 1u);
            nir_push_else(&b_, nif);
            AirVal fv = f_ok ? AirVal{} : make_zero_val(res_tid);
            if (f_ok && !lower_load(fp_p, res_tid, align, fv)) return false;
            if (fv.ssa) nir_store_var(&b_, tmp, fv.ssa, (1u << fv.ssa->num_components) - 1u);
            nir_pop_if(&b_, nif);
            out.ssa = nir_load_var(&b_, tmp);
            return true;
        }
    }
    const int res_kind = (res_tid < cur_mod_->types.size()) ? static_cast<int>(cur_mod_->types[res_tid].kind) : -1;
    const uint32_t res_bw = (res_tid < cur_mod_->types.size()) ? cur_mod_->types[res_tid].bit_width : 0u;
    std::string sel_info;
    if (ptr.kind == PtrKind::Selected) {
        sel_info = ", sel_cond=" + std::to_string(ptr.sel_cond ? 1 : 0) +
                   ", sel_t=" + (ptr.sel_true ? std::string(ptr_kind_name(ptr.sel_true->kind)) : std::string("null")) +
                   ", sel_f=" + (ptr.sel_false ? std::string(ptr_kind_name(ptr.sel_false->kind)) : std::string("null")) +
                   ", t_dead=" + std::to_string(ptr.sel_true && ptr_tree_is_dead_or_null(*ptr.sel_true) ? 1 : 0) +
                   ", f_dead=" + std::to_string(ptr.sel_false && ptr_tree_is_dead_or_null(*ptr.sel_false) ? 1 : 0) +
                   ", t_ok=" + std::to_string(ptr.sel_true && can_scalar_load_from_ptr(*ptr.sel_true) ? 1 : 0) +
                   ", f_ok=" + std::to_string(ptr.sel_false && can_scalar_load_from_ptr(*ptr.sel_false) ? 1 : 0) +
                   ", t_arr=" + std::to_string(ptr.sel_true && ptr.sel_true->is_resource_array_ptr ? 1 : 0) +
                   ", f_arr=" + std::to_string(ptr.sel_false && ptr.sel_false->is_resource_array_ptr ? 1 : 0);
    }
    return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE,
                "load from invalid/untracked pointer origin (fn=" +
                    (cur_fn_ ? cur_fn_->name : std::string("<none>")) +
                    ", ptr_kind=" + ptr_kind_name(ptr.kind) +
                    ", res_tid=" + std::to_string(res_tid) +
                    ", res_kind=" + std::to_string(res_kind) +
                    ", res_bw=" + std::to_string(res_bw) +
                    ", mloc=" + std::to_string(ptr.metal_index) +
                    ", alen=" + std::to_string(ptr.array_length) + sel_info + ")");
}


bool AirToNirLowerer::ptr_tree_is_dead_or_null(const PointerRef &p, int depth) {
    if (depth > 32) return false;
    switch (p.kind) {
        case PtrKind::PredicatedOff:
            return true;
        case PtrKind::Invalid:
            return p.is_null_or_dead_const;
        case PtrKind::Texture:
            return p.is_null_tex;
        case PtrKind::Selected:
            return p.sel_true && p.sel_false &&
                   ptr_tree_is_dead_or_null(*p.sel_true, depth + 1) &&
                   ptr_tree_is_dead_or_null(*p.sel_false, depth + 1);
        default:
            return false;
    }
}


bool AirToNirLowerer::ptr_tree_has_scalar_readable_leaf(const PointerRef &p, int depth) {
    if (depth > 32) return false;
    switch (p.kind) {
        case PtrKind::LocalAlloca:
        case PtrKind::ConstGlobalData:
        case PtrKind::FuncConstGlobal:
        case PtrKind::ConstantBuffer:
        case PtrKind::ArgumentBuffer:
        case PtrKind::GlobalAddr:
        case PtrKind::DeviceBuffer:
        case PtrKind::ThreadgroupBuffer:
        case PtrKind::PredicatedOff:
            return !p.is_resource_array_ptr;
        case PtrKind::Invalid:
            return p.is_null_or_dead_const;
        case PtrKind::Selected:
            return (p.sel_true && ptr_tree_has_scalar_readable_leaf(*p.sel_true, depth + 1)) ||
                   (p.sel_false && ptr_tree_has_scalar_readable_leaf(*p.sel_false, depth + 1));
        default:
            return false;
    }
}


bool AirToNirLowerer::ptr_tree_has_writable_leaf(const PointerRef &p, int depth) {
    if (depth > 32) return false;
    switch (p.kind) {
        case PtrKind::LocalAlloca:
        case PtrKind::GlobalAddr:
        case PtrKind::DeviceBuffer:
        case PtrKind::ThreadgroupBuffer:
            return true;
        case PtrKind::Selected:
            return (p.sel_true && ptr_tree_has_writable_leaf(*p.sel_true, depth + 1)) ||
                   (p.sel_false && ptr_tree_has_writable_leaf(*p.sel_false, depth + 1));
        default:
            return false;
    }
}


bool AirToNirLowerer::lower_store(const PointerRef &ptr, const AirVal &val, uint32_t align) {
    if (!bf16_lowering_enabled() && type_uses_bfloat(val.type_id)) {
        return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "unsupported LLVM bfloat type (BF16 lowering not implemented)");
    }
    if (ptr.kind == PtrKind::PredicatedOff ||
        (ptr.kind == PtrKind::Invalid && ptr.is_null_or_dead_const)) {
        return true;
    }
    if (val.is_agg && val.type_id < cur_mod_->types.size() && cur_mod_->types[val.type_id].kind == TypeKind::Struct) {
        const AirType &st = cur_mod_->types[val.type_id];
        for (uint32_t fi = 0; fi < st.fields.size() && fi < val.agg.size(); ++fi) {
            PointerRef fp = ptr;
            const uint32_t foff = cur_mod_->struct_field_offset(val.type_id, fi);
            if (foff > 0) {
                fp.byte_offset = fp.byte_offset ? nir_iadd_imm(&b_, fp.byte_offset, static_cast<int>(foff))
                                                : nir_imm_int(&b_, static_cast<int>(foff));
            }
            if (!lower_store(fp, val.agg[fi], 1)) return false;
        }
        return true;
    }
    if (val.is_agg && val.type_id < cur_mod_->types.size() && cur_mod_->types[val.type_id].kind == TypeKind::Array) {
        const AirType &at = cur_mod_->types[val.type_id];
        const uint32_t esz = cur_mod_->type_size_bytes(at.elem_type);
        const uint32_t eal = cur_mod_->type_align_bytes(at.elem_type);
        const uint32_t stride = (eal > 1) ? ((esz + eal - 1u) & ~(eal - 1u)) : esz;
        for (uint32_t ei = 0; ei < static_cast<uint32_t>(at.count) && ei < val.agg.size(); ++ei) {
            PointerRef ep = ptr;
            if (ei * stride > 0) {
                ep.byte_offset = ep.byte_offset ? nir_iadd_imm(&b_, ep.byte_offset, static_cast<int>(ei * stride))
                                                : nir_imm_int(&b_, static_cast<int>(ei * stride));
            }
            if (!lower_store(ep, val.agg[ei], 1)) return false;
        }
        return true;
    }
    if (val.is_ptr && ptr.kind == PtrKind::Selected && ptr.sel_cond && ptr.sel_true && ptr.sel_false) {
        nir_def *off = ptr.byte_offset ? ptr.byte_offset : nir_imm_int(&b_, 0);
        bool bv = false;
        if (eval_const_bool(ptr.sel_cond, bv)) {
            PointerRef chosen = bv ? *ptr.sel_true : *ptr.sel_false;
            chosen.byte_offset = off;
            return lower_store(chosen, val, align);
        }
        PointerRef tp = *ptr.sel_true;
        PointerRef fp_p = *ptr.sel_false;
        tp.byte_offset = off;
        fp_p.byte_offset = off;
        ++dynamic_cf_depth_;
        nir_if *nif = nir_push_if(&b_, ptr.sel_cond);
        bool ok = lower_store(tp, val, align);
        nir_push_else(&b_, nif);
        if (ok) ok = lower_store(fp_p, val, align);
        nir_pop_if(&b_, nif);
        --dynamic_cf_depth_;
        return ok;
    }
    if (val.is_ptr && ptr.kind == PtrKind::LocalAlloca && ptr.local_var) {
        nir_def *off = ptr.byte_offset ? ptr.byte_offset : nir_imm_int(&b_, 0);
        uint64_t bo = 0;
        if (eval_const_u64(off, bo)) {
            return store_local_ptr_slot(local_alloca_ptrs_[ptr.local_var][bo], val.ptr, nullptr);
        }
        // Dynamic-offset pointer store into a LocalAlloca (e.g. stack pointer array written in a loop):
        // update every candidate pointer slot matching `off == slot_off`.
        std::vector<uint64_t> target_offs;
        if (auto oit = local_alloca_ptr_offsets_.find(ptr.local_var);
            oit != local_alloca_ptr_offsets_.end() && !oit->second.empty()) {
            target_offs = oit->second;
        }
        auto &slot_map = local_alloca_ptrs_[ptr.local_var];
        for (const auto &[so, _] : slot_map) {
            if (std::find(target_offs.begin(), target_offs.end(), so) == target_offs.end()) {
                target_offs.push_back(so);
            }
        }
        if (target_offs.empty() && glsl_type_is_array(ptr.local_var->type)) {
            const uint32_t total_bytes = glsl_get_length(ptr.local_var->type) * 4u;
            const uint32_t ptr_stride = 8u;
            if (total_bytes >= ptr_stride && total_bytes / ptr_stride <= 64u) {
                for (uint32_t so = 0; so + ptr_stride <= total_bytes; so += ptr_stride) {
                    target_offs.push_back(so);
                }
            }
        }
        if (!target_offs.empty()) {
            std::sort(target_offs.begin(), target_offs.end());
            for (uint64_t slot_off : target_offs) {
                nir_def *match = nir_ieq(&b_, off, nir_imm_intN_t(&b_, slot_off, off->bit_size));
                if (!store_local_ptr_slot(slot_map[slot_off], val.ptr, match)) return false;
            }
            return true;
        }
    }
    if (val.is_ptr && val.ptr.kind == PtrKind::GlobalAddr) {
        nir_def *pair = nir_unpack_64_2x32(&b_, effective_global_va(val.ptr));
        if (ptr.kind == PtrKind::GlobalAddr) {
            nir_def *addr = effective_global_va(ptr);
            struct _nir_store_global_indices gidx{};
            gidx.write_mask = 0x3u;
            gidx.align_mul = std::max(4u, align);
            gidx.align_offset = 0;
            _nir_build_store_global(&b_, pair, addr, gidx);
            return true;
        }
        if (ptr.kind == PtrKind::DeviceBuffer) {
            nir_def *off = ptr.byte_offset ? ptr.byte_offset : nir_imm_int(&b_, 0);
            nir_def *buf = opts_.bindless
                               ? make_bindless_handle(stage_desc_set(), ptr.desc_slot)
                               : nir_imm_int(&b_, static_cast<int>(ptr.metal_index));
            struct _nir_store_ssbo_indices idx{};
            idx.write_mask = 0x3u;
            idx.align_mul = std::max(4u, align);
            idx.align_offset = 0;
            _nir_build_store_ssbo(&b_, pair, buf, off, idx);
            return true;
        }
        if (ptr.kind == PtrKind::ThreadgroupBuffer) {
            nir_def *off = ptr.byte_offset ? ptr.byte_offset : nir_imm_int(&b_, 0);
            nir_def *sh_off = threadgroup_offset(ptr, off);
            struct _nir_store_shared_indices idx{};
            idx.base = 0;
            idx.write_mask = 0x3u;
            idx.align_mul = std::max(4u, align);
            idx.align_offset = 0;
            _nir_build_store_shared(&b_, pair, sh_off, idx);
            return true;
        }
        if (opts_.tier2_argbuf && ptr.kind == PtrKind::LocalAlloca && ptr.local_var && !ptr.local_is_scalar_or_vec) {
            nir_def *off = ptr.byte_offset ? ptr.byte_offset : nir_imm_int(&b_, 0);
            nir_def *widx = nir_ushr_imm(&b_, off, 2);
            nir_store_deref(&b_, nir_build_deref_array(&b_, nir_build_deref_var(&b_, ptr.local_var), widx),
                            nir_channel(&b_, pair, 0), 0x1u);
            nir_store_deref(&b_, nir_build_deref_array(&b_, nir_build_deref_var(&b_, ptr.local_var), nir_iadd_imm(&b_, widx, 1)),
                            nir_channel(&b_, pair, 1), 0x1u);
            return true;
        }
    }
    if (!val.ssa) return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "store of non-SSA value (ptr=" + std::string(ptr_kind_name(ptr.kind)) + ", val_is_ptr=" + std::to_string(val.is_ptr) + ", val_ptr=" + std::string(ptr_kind_name(val.ptr.kind)) + ", val_is_agg=" + std::to_string(val.is_agg) + ", val_tid=" + std::to_string(val.type_id) + ")");
    uint32_t nc = val.ssa->num_components;
    uint32_t bs = val.ssa->bit_size;
    const bool is_half_mem = (val.type_id < cur_mod_->types.size()) &&
                             (cur_mod_->types[val.type_id].kind == TypeKind::Half ||
                              (cur_mod_->types[val.type_id].kind == TypeKind::Vector &&
                               cur_mod_->types[cur_mod_->types[val.type_id].elem_type].kind == TypeKind::Half));
    nir_def *sv = val.ssa;
    if (is_half_mem && !opts_.allow_fp16 && bs == 32) {
        sv = nir_f2f16(&b_, sv);
        bs = 16;
    } else if (bs == 1) {
        sv = nir_b2i8(&b_, sv);
        bs = 8;
    }
    const uint32_t eff_align = std::max(1u, align ? align : (bs / 8u));
    nir_def *off = ptr.byte_offset ? ptr.byte_offset : nir_imm_int(&b_, 0);
    const uint32_t wrmask = (1u << nc) - 1u;

    if (in_static_init_) {
        if (ptr.kind == PtrKind::FuncConstGlobal) {
            return true; // Direct FC globals already resolve via load_func_constant()
        }
        if (ptr.kind == PtrKind::ConstGlobalData && ptr.local_var && glsl_type_is_array(ptr.local_var->type)) {
            store_to_word_array(ptr.local_var, off, val.ssa, val.type_id);
            // Keep compile-time constant shadow buffer in sync for FC-derived static_init globals,
            // but immediately invalidate if this store executes inside a non-folded dynamic branch/loop!
            auto sit = const_global_shadow_.find(ptr.local_var);
            if (sit != const_global_shadow_.end()) {
                if (dynamic_cf_depth_ > 0) {
                    const_global_shadow_.erase(sit);
                    return true;
                }
                uint64_t bo = 0;
                bool ok = eval_const_u64(off, bo);
                const uint32_t mem_bs = is_half_mem ? 16u : (val.ssa->bit_size == 1 ? 8u : val.ssa->bit_size);
                const uint32_t eb = std::max(1u, mem_bs / 8u);
                if (ok && !(is_half_mem && val.ssa->bit_size == 32)) {
                    for (uint32_t ci = 0; ci < nc && ok; ++ci) {
                        uint64_t lane_v = 0;
                        if (!eval_const_u64(val.ssa, lane_v, ci)) { ok = false; break; }
                        for (uint32_t bi = 0; bi < eb; ++bi) {
                            const uint64_t pos = bo + ci * eb + bi;
                            const uint32_t wi = static_cast<uint32_t>(pos / 4u);
                            const uint32_t sh = static_cast<uint32_t>((pos % 4u) * 8u);
                            if (wi < sit->second.size()) {
                                const uint32_t byte = static_cast<uint32_t>((lane_v >> (bi * 8u)) & 0xFFu);
                                sit->second[wi] = (sit->second[wi] & ~(0xFFu << sh)) | (byte << sh);
                            }
                        }
                    }
                } else {
                    ok = false;
                }
                if (!ok) const_global_shadow_.erase(sit);
            }
            return true;
        }
    }
    if (ptr.kind == PtrKind::LocalAlloca) {
        if (ptr.local_is_scalar_or_vec && ptr.local_elem_tid == val.type_id) {
            nir_store_var(&b_, ptr.local_var, val.ssa, wrmask);
            return true;
        }
        if (ptr.local_is_typed_array && ptr.local_elem_tid == val.type_id && ptr.local_elem_stride > 0) {
            nir_def *idx = nir_udiv_imm(&b_, off, ptr.local_elem_stride);
            nir_deref_instr *d = nir_build_deref_array(&b_, nir_build_deref_var(&b_, ptr.local_var), idx);
            nir_store_deref(&b_, d, val.ssa, wrmask);
            return true;
        }
        if (!ptr.local_var || !glsl_type_is_array(ptr.local_var->type)) {
            return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "mismatched raw store to typed alloca");
        }
        store_to_word_array(ptr.local_var, off, val.ssa, val.type_id);
        return true;
    }
    if (ptr.kind == PtrKind::GlobalAddr) {
        nir_def *addr = effective_global_va(ptr);
        const uint32_t elem_bytes = std::max(1u, bs / 8u);
        if (nc <= 4u) {
            struct _nir_store_global_indices gidx{};
            gidx.write_mask = wrmask;
            gidx.align_mul = eff_align;
            gidx.align_offset = 0;
            _nir_build_store_global(&b_, sv, addr, gidx);
        } else {
            for (uint32_t ci = 0; ci < nc; ) {
                const uint32_t chunk = std::min(4u, nc - ci);
                nir_def *caddr = (ci == 0) ? addr : nir_iadd_imm(&b_, addr, static_cast<int64_t>(ci * elem_bytes));
                nir_def *clanes[4];
                for (uint32_t k = 0; k < chunk; ++k) clanes[k] = nir_channel(&b_, sv, ci + k);
                nir_def *cv = (chunk == 1) ? clanes[0] : nir_vec(&b_, clanes, chunk);
                struct _nir_store_global_indices gidx{};
                gidx.write_mask = (1u << chunk) - 1u;
                gidx.align_mul = eff_align;
                gidx.align_offset = 0;
                _nir_build_store_global(&b_, cv, caddr, gidx);
                ci += chunk;
            }
        }
        return true;
    }
    if (ptr.kind == PtrKind::DeviceBuffer) {
        static const bool sEnablePackUchar4Store = []() {
            const char *e = std::getenv("NM_AIR_PACK_UCHAR4_STORE");
            return e && e[0] == '1';
        }();
        if (sEnablePackUchar4Store &&
            entry_.stage == AirStage::Compute &&
            bs == 8u && nc == 4u && wrmask == 0xFu && eff_align >= 4u) {
            nir_def *c0 = nir_u2u32(&b_, nir_channel(&b_, sv, 0));
            nir_def *c1 = nir_ishl_imm(&b_, nir_u2u32(&b_, nir_channel(&b_, sv, 1)), 8);
            nir_def *c2 = nir_ishl_imm(&b_, nir_u2u32(&b_, nir_channel(&b_, sv, 2)), 16);
            nir_def *c3 = nir_ishl_imm(&b_, nir_u2u32(&b_, nir_channel(&b_, sv, 3)), 24);
            nir_def *packed = nir_ior(&b_, nir_ior(&b_, c0, c1), nir_ior(&b_, c2, c3));
            nir_def *buf = opts_.bindless
                               ? make_bindless_handle(stage_desc_set(), ptr.desc_slot)
                               : nir_imm_int(&b_, static_cast<int>(ptr.metal_index));
            struct _nir_store_ssbo_indices idx{};
            idx.write_mask = 1u;
            idx.align_mul = eff_align;
            idx.align_offset = 0;
            _nir_build_store_ssbo(&b_, packed, buf, off, idx);
            return true;
        }
        static const bool sEnable8BitGlobalStore = []() {
            const char *e = std::getenv("NM_AIR_8BIT_GLOBAL_STORE");
            return !e || !e[0] || e[0] != '0';
        }();
        if (sEnable8BitGlobalStore &&
            entry_.stage == AirStage::Compute &&
            opts_.bindless &&
            (bs < 16u || eff_align < 2u) &&
            can_materialize_buffer_va(ptr)) {
            if (nir_def *addr = materialize_buffer_va(ptr)) {
                const uint32_t elem_bytes = std::max(1u, bs / 8u);
                if (nc <= 4u) {
                    struct _nir_store_global_indices gidx{};
                    gidx.write_mask = wrmask;
                    gidx.align_mul = eff_align;
                    gidx.align_offset = 0;
                    _nir_build_store_global(&b_, sv, addr, gidx);
                } else {
                    for (uint32_t ci = 0; ci < nc; ) {
                        const uint32_t chunk = std::min(4u, nc - ci);
                        nir_def *caddr = (ci == 0) ? addr : nir_iadd_imm(&b_, addr, static_cast<int64_t>(ci * elem_bytes));
                        nir_def *clanes[4];
                        for (uint32_t k = 0; k < chunk; ++k) clanes[k] = nir_channel(&b_, sv, ci + k);
                        nir_def *cv = (chunk == 1) ? clanes[0] : nir_vec(&b_, clanes, chunk);
                        struct _nir_store_global_indices gidx{};
                        gidx.write_mask = (1u << chunk) - 1u;
                        gidx.align_mul = eff_align;
                        gidx.align_offset = 0;
                        _nir_build_store_global(&b_, cv, caddr, gidx);
                        ci += chunk;
                    }
                }
                return true;
            }
        }
        nir_def *buf = opts_.bindless
                           ? make_bindless_handle(stage_desc_set(), ptr.desc_slot)
                           : nir_imm_int(&b_, static_cast<int>(ptr.metal_index));
        struct _nir_store_ssbo_indices idx{};
        idx.write_mask = wrmask;
        idx.align_mul = eff_align;
        idx.align_offset = 0;
        _nir_build_store_ssbo(&b_, sv, buf, off, idx);
        return true;
    }
    if (ptr.kind == PtrKind::ThreadgroupBuffer) {
        nir_def *sh_off = threadgroup_offset(ptr, off);
        struct _nir_store_shared_indices idx{};
        idx.base = 0;
        idx.write_mask = wrmask;
        idx.align_mul = eff_align;
        idx.align_offset = 0;
        _nir_build_store_shared(&b_, sv, sh_off, idx);
        return true;
    }
    if (ptr.kind == PtrKind::Selected && ptr.sel_cond && ptr.sel_true && ptr.sel_false) {
        bool bv = false;
        if (eval_const_bool(ptr.sel_cond, bv)) {
            PointerRef chosen = bv ? *ptr.sel_true : *ptr.sel_false;
            chosen.byte_offset = off;
            return lower_store(chosen, val, align);
        }
        const bool t_writable = ptr_tree_has_writable_leaf(*ptr.sel_true);
        const bool f_writable = ptr_tree_has_writable_leaf(*ptr.sel_false);
        if (!t_writable && !f_writable) {
            return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE,
                        "store to read-only or untracked Selected pointer (fn=" +
                            (cur_fn_ ? cur_fn_->name : std::string("<none>")) + ")");
        }
        PointerRef tp = *ptr.sel_true;
        PointerRef fp_p = *ptr.sel_false;
        tp.byte_offset = off;
        fp_p.byte_offset = off;
        ++dynamic_cf_depth_;
        nir_if *nif = nir_push_if(&b_, ptr.sel_cond);
        bool ok = true;
        if (t_writable) ok = lower_store(tp, val, align);
        if (f_writable) {
            nir_push_else(&b_, nif);
            if (ok) ok = lower_store(fp_p, val, align);
        }
        nir_pop_if(&b_, nif);
        --dynamic_cf_depth_;
        return ok;
    }
    return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE,
                "store to read-only or untracked pointer origin (fn=" +
                    (cur_fn_ ? cur_fn_->name : std::string("<none>")) +
                    ", ptr_kind=" + ptr_kind_name(ptr.kind) +
                    ", is_null=" + std::to_string(ptr.is_null_or_dead_const ? 1 : 0) + ")");
}


bool AirToNirLowerer::lower_cast_val(const AirVal &src, uint32_t dst_tid, uint32_t opcode, AirVal &out) {
    out.type_id = dst_tid;
    if (opcode == 0xFFFFu) { // Freeze / identity
        out = src;
        return true;
    }
    if (src.is_ptr && (opcode == 11 || opcode == 12)) { // BitCast / AddrSpaceCast on pointer
        out = src;
        out.type_id = dst_tid;
        if (dst_tid < cur_mod_->types.size() && cur_mod_->types[dst_tid].kind == TypeKind::Pointer) {
            out.ptr.pointee_tid = cur_mod_->types[dst_tid].elem_type;
            if (opcode == 12) {
                out.ptr.is_constant_space = (cur_mod_->types[dst_tid].addr_space == 2u);
            } else if (cur_mod_->types[dst_tid].addr_space == 2u) {
                out.ptr.is_constant_space = true;
            }
        }
        return true;
    }
    if (src.is_ptr && opcode == 9) { // PtrToInt
        uint32_t dnc = 1, dbs = 64;
        bool dfp = false;
        if (!get_vec_info(dst_tid, dnc, dbs, dfp)) return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "PtrToInt unsupported dst type");
        nir_def *va = (src.ptr.kind == PtrKind::GlobalAddr)
                          ? effective_global_va(src.ptr)
                          : (src.ptr.byte_offset ? nir_u2u64(&b_, src.ptr.byte_offset) : nir_imm_int64(&b_, 0));
        out.ssa = (dbs == 64) ? va : nir_u2uN(&b_, va, dbs);
        return true;
    }
    if (opcode == 10 && src.ssa &&
        dst_tid < cur_mod_->types.size() && cur_mod_->types[dst_tid].kind == TypeKind::Pointer) { // IntToPtr
        out.is_ptr = true;
        out.ptr = PointerRef{};
        out.ptr.kind = PtrKind::GlobalAddr;
        out.ptr.global_va = (src.ssa->bit_size == 64) ? src.ssa : nir_u2u64(&b_, src.ssa);
        out.ptr.pointee_tid = cur_mod_->types[dst_tid].elem_type;
        out.ptr.byte_offset = nir_imm_int(&b_, 0);
        out.ptr.is_constant_space = (cur_mod_->types[dst_tid].addr_space == 2u);
        return true;
    }
    if (!src.ssa) {
        return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "cast on non-SSA value (opcode=" + std::to_string(opcode) + ")");
    }
    uint32_t dnc = 1, dbs = 32;
    bool dfp = false;
    if (!get_vec_info(dst_tid, dnc, dbs, dfp)) {
        return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "cast to unsupported destination type");
    }
    nir_def *s = src.ssa;
    const uint32_t sbs = s->bit_size;
    const bool src_is_bf16 = bf16_lowering_enabled() && is_bf16_type(src.type_id);
    const bool dst_is_bf16 = bf16_lowering_enabled() && is_bf16_type(dst_tid);
    switch (opcode) {
        case 0: // Trunc
            if (dbs == 1) out.ssa = (sbs == 1) ? s : nir_i2b(&b_, nir_iand_imm(&b_, s, 1));
            else if (sbs == 1) out.ssa = nir_b2iN(&b_, s, dbs);
            else out.ssa = nir_u2uN(&b_, s, dbs);
            return true;
        case 1: // ZExt
            if (sbs == 1) out.ssa = nir_b2iN(&b_, s, dbs);
            else out.ssa = nir_u2uN(&b_, s, dbs);
            return true;
        case 2: // SExt
            if (sbs == 1) out.ssa = nir_bcsel(&b_, s, nir_imm_intN_t(&b_, ~uint64_t(0), dbs), nir_imm_intN_t(&b_, 0, dbs));
            else out.ssa = nir_i2iN(&b_, s, dbs);
            return true;
        case 3: // FPToUI
            out.ssa = nir_f2uN(&b_, src_is_bf16 ? bf16_to_f32(s) : s, dbs);
            return true;
        case 4: // FPToSI
            out.ssa = nir_f2iN(&b_, src_is_bf16 ? bf16_to_f32(s) : s, dbs);
            return true;
        case 5: { // UIToFP
            nir_def *fpv = (sbs == 1) ? nir_b2fN(&b_, s, dst_is_bf16 ? 32u : dbs)
                                      : nir_u2fN(&b_, s, dst_is_bf16 ? 32u : dbs);
            out.ssa = dst_is_bf16 ? f32_to_bf16(fpv) : fpv;
            return true;
        }
        case 6: { // SIToFP
            nir_def *fpv = (sbs == 1) ? nir_fneg(&b_, nir_b2fN(&b_, s, dst_is_bf16 ? 32u : dbs))
                                      : nir_i2fN(&b_, s, dst_is_bf16 ? 32u : dbs);
            out.ssa = dst_is_bf16 ? f32_to_bf16(fpv) : fpv;
            return true;
        }
        case 7: { // FPTrunc
            if (dst_is_bf16) out.ssa = src_is_bf16 ? s : f32_to_bf16(s);
            else if (src_is_bf16) { nir_def *f32 = bf16_to_f32(s); out.ssa = (dbs == 32u) ? f32 : nir_f2fN(&b_, f32, dbs); }
            else out.ssa = nir_f2fN(&b_, s, dbs);
            return true;
        }
        case 8: { // FPExt
            if (src_is_bf16) { nir_def *f32 = bf16_to_f32(s); out.ssa = dst_is_bf16 ? s : ((dbs == 32u) ? f32 : nir_f2fN(&b_, f32, dbs)); }
            else if (dst_is_bf16) out.ssa = f32_to_bf16(s);
            else out.ssa = nir_f2fN(&b_, s, dbs);
            return true;
        }
        case 11: // BitCast
            if (s->num_components == dnc && sbs == dbs) {
                out.ssa = s;
                return true;
            }
            if (s->num_components * sbs == dnc * dbs) {
                out.ssa = nir_bitcast_vector(&b_, s, dbs);
                return true;
            }
            // Handle promoted half bitcast (e.g. half <-> i16 when allow_fp16=false)
            if (!opts_.allow_fp16 && s->num_components == dnc) {
                if (sbs == 32 && dbs == 16) { out.ssa = nir_f2f16(&b_, s); return true; }
                if (sbs == 16 && dbs == 32) { out.ssa = nir_f2f32(&b_, s); return true; }
            }
            return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "mismatched bitcast width");
        default:
            return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "unsupported LLVM cast opcode " + std::to_string(opcode));
    }
}


nir_def *AirToNirLowerer::lower_air_convert(const std::string &name, nir_def *src) {
    // Pattern: air.convert.<dst_cls>.<dst_ty>.<src_cls>.<src_ty>[.sat][_rte|_rtz|_rtp|_rtn]
    // Example: air.convert.f.f32.u.i32, air.convert.u.i32.f.f32, air.convert.f.v2f32.u.v2i16
    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos < name.size()) {
        size_t dot = name.find('.', pos);
        if (dot == std::string::npos) dot = name.size();
        parts.push_back(name.substr(pos, dot - pos));
        pos = dot + 1;
    }
    if (parts.size() < 6) return nullptr;
    const std::string &dcls = parts[2];
    const std::string &dty = parts[3];
    const std::string &scls = parts[4];
    bool sat = false;
    enum class RoundMode { None, Rte, Rtp, Rtn, Rtz } rmode = RoundMode::None;
    for (size_t i = 6; i < parts.size(); ++i) {
        if (parts[i] == "sat") sat = true;
        else if (parts[i] == "rte" || parts[i] == "_rte") rmode = RoundMode::Rte;
        else if (parts[i] == "rtp" || parts[i] == "_rtp") rmode = RoundMode::Rtp;
        else if (parts[i] == "rtn" || parts[i] == "_rtn") rmode = RoundMode::Rtn;
        else if (parts[i] == "rtz" || parts[i] == "_rtz") rmode = RoundMode::Rtz;
    }
    if (rmode == RoundMode::None) {
        if (contains(name, "_rte")) rmode = RoundMode::Rte;
        else if (contains(name, "_rtp")) rmode = RoundMode::Rtp;
        else if (contains(name, "_rtn")) rmode = RoundMode::Rtn;
        else if (contains(name, "_rtz")) rmode = RoundMode::Rtz;
    }
    auto apply_fp_round = [&](nir_def *v) -> nir_def * {
        if (rmode == RoundMode::Rte) return nir_fround_even(&b_, v);
        if (rmode == RoundMode::Rtp) return nir_fceil(&b_, v);
        if (rmode == RoundMode::Rtn) return nir_ffloor(&b_, v);
        return v;
    };
    auto parse_bits = [&](const std::string &ty) -> uint32_t {
        size_t p = ty.find_first_of("fi", 0);
        if (ty[0] == 'v') p = ty.find_first_of("fi", 2);
        if (p == std::string::npos) return 32;
        uint32_t bw = static_cast<uint32_t>(std::strtoul(ty.c_str() + p + 1, nullptr, 10));
        if (ty[p] == 'f' && bw == 16 && !opts_.allow_fp16) return 32;
        return bw;
    };
    const uint32_t dbs = parse_bits(dty);
    nir_def *x = src;

    if (dcls == "f") {
        if (scls == "f") {
            return (x->bit_size == dbs) ? x : nir_f2fN(&b_, x, dbs);
        }
        if (scls == "u") {
            return (x->bit_size == 1) ? nir_b2fN(&b_, x, dbs) : nir_u2fN(&b_, x, dbs);
        }
        if (scls == "s") {
            return (x->bit_size == 1) ? nir_fneg(&b_, nir_b2fN(&b_, x, dbs)) : nir_i2fN(&b_, x, dbs);
        }
    } else if (dcls == "u") {
        if (dbs == 1) {
            if (x->bit_size == 1) return x;
            return (scls == "f") ? nir_fneu(&b_, x, nir_imm_floatN_t(&b_, 0.0, x->bit_size))
                                 : nir_ine_imm(&b_, x, 0);
        }
        if (scls == "f") {
            x = apply_fp_round(x);
            if (sat) {
                // Use exact max representable IEEE-754 float strictly within destination integer range
                // so f32(UINT32_MAX) never rounds up to 2^32 (4294967296.0f) and overflows f2u32!
                double maxv = 0.0;
                if (x->bit_size == 16 && dbs >= 16) {
                    maxv = 65504.0;
                } else if (dbs >= 64) {
                    maxv = (x->bit_size == 32) ? 18446742974197923840.0 : 18446744073709549568.0;
                } else if (dbs == 32 && x->bit_size == 32) {
                    maxv = 4294967040.0; // 0x1.fffffep+31
                } else {
                    maxv = static_cast<double>((1ull << dbs) - 1ull);
                }
                x = nir_fclamp(&b_, x, nir_imm_floatN_t(&b_, 0.0, x->bit_size),
                               nir_imm_floatN_t(&b_, maxv, x->bit_size));
            }
            return nir_f2uN(&b_, x, dbs);
        }
        if (x->bit_size == 1) {
            return nir_b2iN(&b_, x, dbs);
        }
        if (scls == "s") {
            if (sat) {
                x = nir_imax(&b_, x, nir_imm_intN_t(&b_, 0, x->bit_size));
                if (dbs < x->bit_size) {
                    x = nir_imin(&b_, x, nir_imm_intN_t(&b_, (1ull << dbs) - 1ull, x->bit_size));
                }
                return nir_u2uN(&b_, x, dbs);
            }
            // Non-saturating signed-to-unsigned conversion sign-extends narrow signed inputs (s8(-1) -> u32(0xFFFFFFFF)).
            return nir_i2iN(&b_, x, dbs);
        }
        if (scls == "u") {
            if (sat && dbs < x->bit_size) {
                x = nir_umin(&b_, x, nir_imm_intN_t(&b_, (1ull << dbs) - 1ull, x->bit_size));
            }
            return nir_u2uN(&b_, x, dbs);
        }
    } else if (dcls == "s") {
        if (dbs == 1) {
            if (x->bit_size == 1) return x;
            return (scls == "f") ? nir_fneu(&b_, x, nir_imm_floatN_t(&b_, 0.0, x->bit_size))
                                 : nir_ine_imm(&b_, x, 0);
        }
        if (scls == "f") {
            x = apply_fp_round(x);
            if (sat) {
                double minv = -static_cast<double>(1ull << (dbs - 1));
                double maxv = 0.0;
                if (x->bit_size == 16 && dbs >= 17) {
                    minv = -65504.0;
                    maxv = 65504.0;
                } else if (dbs == 16 && x->bit_size == 16) {
                    minv = -32768.0;
                    maxv = 32752.0; // max f16 < 32768
                } else if (dbs >= 64) {
                    minv = -9223372036854775808.0;
                    maxv = (x->bit_size == 32) ? 9223371487098961920.0 : 9223372036854774784.0;
                } else if (dbs == 32 && x->bit_size == 32) {
                    maxv = 2147483520.0; // 0x1.fffffep+30
                } else {
                    maxv = static_cast<double>((1ull << (dbs - 1)) - 1ull);
                }
                x = nir_fclamp(&b_, x, nir_imm_floatN_t(&b_, minv, x->bit_size),
                               nir_imm_floatN_t(&b_, maxv, x->bit_size));
            }
            return nir_f2iN(&b_, x, dbs);
        }
        if (x->bit_size == 1) {
            if (scls == "s") {
                return nir_bcsel(&b_, x, nir_imm_intN_t(&b_, ~uint64_t(0), dbs),
                                 nir_imm_intN_t(&b_, 0, dbs));
            }
            return nir_b2iN(&b_, x, dbs);
        }
        if (scls == "u") {
            if (sat && dbs <= x->bit_size) {
                x = nir_umin(&b_, x, nir_imm_intN_t(&b_, (1ull << (dbs - 1)) - 1ull, x->bit_size));
            }
            return nir_u2uN(&b_, x, dbs);
        }
        if (scls == "s") {
            if (sat && dbs < x->bit_size) {
                const int64_t mn = -(int64_t(1) << (dbs - 1));
                const int64_t mx = (int64_t(1) << (dbs - 1)) - 1;
                x = nir_imax(&b_, x, nir_imm_intN_t(&b_, static_cast<uint64_t>(mn), x->bit_size));
                x = nir_imin(&b_, x, nir_imm_intN_t(&b_, static_cast<uint64_t>(mx), x->bit_size));
            }
            return nir_i2iN(&b_, x, dbs);
        }
    }
    return nullptr;
}


nir_atomic_op AirToNirLowerer::map_atomic_op(const std::string &op_str, bool is_signed, bool is_fp) {
    if (op_str == "add") return is_fp ? nir_atomic_op_fadd : nir_atomic_op_iadd;
    if (op_str == "xchg" || op_str == "exchange") return nir_atomic_op_xchg;
    if (op_str == "and") return nir_atomic_op_iand;
    if (op_str == "or")  return nir_atomic_op_ior;
    if (op_str == "xor") return nir_atomic_op_ixor;
    if (op_str == "min") return is_fp ? nir_atomic_op_fmin : (is_signed ? nir_atomic_op_imin : nir_atomic_op_umin);
    if (op_str == "max") return is_fp ? nir_atomic_op_fmax : (is_signed ? nir_atomic_op_imax : nir_atomic_op_umax);
    return nir_atomic_op_iadd;
}


bool AirToNirLowerer::lower_atomic_rmw(const PointerRef &ptr,
                      nir_atomic_op aop,
                      nir_def *val,
                      bool force_local,
                      nir_def *&out_def) {
    nir_def *off = ptr.byte_offset ? ptr.byte_offset : nir_imm_int(&b_, 0);
    if (ptr.kind == PtrKind::PredicatedOff) {
        out_def = nir_imm_zero(&b_, val ? val->num_components : 1u, val ? val->bit_size : 32u);
        return true;
    }
    if (ptr.kind == PtrKind::Selected && ptr.sel_cond && ptr.sel_true && ptr.sel_false) {
        bool bv = false;
        if (eval_const_bool(ptr.sel_cond, bv)) {
            PointerRef chosen = bv ? *ptr.sel_true : *ptr.sel_false;
            chosen.byte_offset = off;
            return lower_atomic_rmw(chosen, aop, val, force_local, out_def);
        }
        const struct glsl_type *vt = (val->bit_size == 64) ? glsl_uint64_t_type()
                                   : ((val->bit_size == 16) ? glsl_uint16_t_type() : glsl_uint_type());
        nir_variable *tmp = create_temp_var(vt, "sel_atom");
        PointerRef tp = *ptr.sel_true;
        PointerRef fp_p = *ptr.sel_false;
        tp.byte_offset = off;
        fp_p.byte_offset = off;
        ++dynamic_cf_depth_;
        nir_if *nif = nir_push_if(&b_, ptr.sel_cond);
        nir_def *tv = nullptr;
        bool ok = lower_atomic_rmw(tp, aop, val, force_local, tv);
        if (ok && tv) nir_store_var(&b_, tmp, tv, 1);
        nir_push_else(&b_, nif);
        nir_def *fv = nullptr;
        if (ok) ok = lower_atomic_rmw(fp_p, aop, val, force_local, fv);
        if (ok && fv) nir_store_var(&b_, tmp, fv, 1);
        nir_pop_if(&b_, nif);
        --dynamic_cf_depth_;
        if (!ok) return false;
        out_def = nir_load_var(&b_, tmp);
        return true;
    }
    if (force_local || ptr.kind == PtrKind::ThreadgroupBuffer) {
        // B1-P0.2: Mesa ir3 emit_intrinsic_atomic_shared() ignores nir_intrinsic_base(intr)
        // and only reads src[0] -> fold shared_base + off into src[0] and set idx.base = 0!
        nir_def *sh_off = threadgroup_offset(ptr, off);
        struct _nir_shared_atomic_indices idx{};
        idx.base = 0;
        idx.atomic_op = aop;
        out_def = _nir_build_shared_atomic(&b_, val->bit_size, sh_off, val, idx);
        return true;
    }
    if (ptr.kind == PtrKind::GlobalAddr) {
        nir_def *addr = effective_global_va(ptr);
        struct _nir_global_atomic_indices gidx{};
        gidx.atomic_op = aop;
        out_def = _nir_build_global_atomic(&b_, val->bit_size, addr, val, gidx);
        return true;
    }
    if (ptr.kind != PtrKind::DeviceBuffer) {
        return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "atomic RMW on non-device/non-threadgroup pointer");
    }
    nir_def *buf = opts_.bindless ? make_bindless_handle(stage_desc_set(), ptr.desc_slot)
                                  : nir_imm_int(&b_, static_cast<int>(ptr.metal_index));
    struct _nir_ssbo_atomic_indices idx{};
    idx.atomic_op = aop;
    out_def = _nir_build_ssbo_atomic(&b_, val->bit_size, buf, off, val, idx);
    return true;
}


bool AirToNirLowerer::lower_atomic_cmpxchg(const PointerRef &ptr,
                          nir_def *cmp,
                          nir_def *nw,
                          bool force_local,
                          nir_def *&out_def) {
    nir_def *off = ptr.byte_offset ? ptr.byte_offset : nir_imm_int(&b_, 0);
    if (ptr.kind == PtrKind::PredicatedOff) {
        out_def = nir_imm_zero(&b_, cmp ? cmp->num_components : 1u, cmp ? cmp->bit_size : 32u);
        return true;
    }
    if (ptr.kind == PtrKind::Selected && ptr.sel_cond && ptr.sel_true && ptr.sel_false) {
        bool bv = false;
        if (eval_const_bool(ptr.sel_cond, bv)) {
            PointerRef chosen = bv ? *ptr.sel_true : *ptr.sel_false;
            chosen.byte_offset = off;
            return lower_atomic_cmpxchg(chosen, cmp, nw, force_local, out_def);
        }
        const struct glsl_type *vt = (cmp->bit_size == 64) ? glsl_uint64_t_type()
                                   : ((cmp->bit_size == 16) ? glsl_uint16_t_type() : glsl_uint_type());
        nir_variable *tmp = create_temp_var(vt, "sel_cas");
        PointerRef tp = *ptr.sel_true;
        PointerRef fp_p = *ptr.sel_false;
        tp.byte_offset = off;
        fp_p.byte_offset = off;
        ++dynamic_cf_depth_;
        nir_if *nif = nir_push_if(&b_, ptr.sel_cond);
        nir_def *tv = nullptr;
        bool ok = lower_atomic_cmpxchg(tp, cmp, nw, force_local, tv);
        if (ok && tv) nir_store_var(&b_, tmp, tv, 1);
        nir_push_else(&b_, nif);
        nir_def *fv = nullptr;
        if (ok) ok = lower_atomic_cmpxchg(fp_p, cmp, nw, force_local, fv);
        if (ok && fv) nir_store_var(&b_, tmp, fv, 1);
        nir_pop_if(&b_, nif);
        --dynamic_cf_depth_;
        if (!ok) return false;
        out_def = nir_load_var(&b_, tmp);
        return true;
    }
    if (force_local || ptr.kind == PtrKind::ThreadgroupBuffer) {
        // B1-P0.2: fold shared_base + off into src[0] and set idx.base = 0!
        nir_def *sh_off = threadgroup_offset(ptr, off);
        struct _nir_shared_atomic_swap_indices idx{};
        idx.base = 0;
        idx.atomic_op = nir_atomic_op_cmpxchg;
        out_def = _nir_build_shared_atomic_swap(&b_, cmp->bit_size, sh_off, cmp, nw, idx);
        return true;
    }
    if (ptr.kind == PtrKind::GlobalAddr) {
        nir_def *addr = effective_global_va(ptr);
        struct _nir_global_atomic_swap_indices gidx{};
        gidx.atomic_op = nir_atomic_op_cmpxchg;
        out_def = _nir_build_global_atomic_swap(&b_, cmp->bit_size, addr, cmp, nw, gidx);
        return true;
    }
    if (ptr.kind != PtrKind::DeviceBuffer) {
        return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "atomic cmpxchg on non-device/non-threadgroup pointer");
    }
    for (auto &b : meta_.bindings) {
        if (b.kind == A830_AIR_BIND_BUFFER_DEVICE && b.desc_slot == ptr.desc_slot) {
            b.access |= A830_AIR_ACCESS_WRITE;
        }
    }
    nir_def *buf = opts_.bindless ? make_bindless_handle(stage_desc_set(), ptr.desc_slot)
                                  : nir_imm_int(&b_, static_cast<int>(ptr.metal_index));
    struct _nir_ssbo_atomic_swap_indices idx{};
    idx.atomic_op = nir_atomic_op_cmpxchg;
    out_def = _nir_build_ssbo_atomic_swap(&b_, cmp->bit_size, buf, off, cmp, nw, idx);
    return true;
}

#endif // A830_AIR_HAS_MESA

} // namespace a830::air
