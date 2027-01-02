// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "air_to_nir_internal.hpp"

namespace a830::air {

#ifdef A830_AIR_HAS_MESA


bool AirToNirLowerer::emit_stage_outputs(const AirVal &ret_val) {
    return emit_stage_outputs_list(entry_.outputs, ret_val);
}


bool AirToNirLowerer::emit_stage_outputs_list(const std::vector<AirOutputMeta> &outputs_list, const AirVal &ret_val) {
    if (entry_.stage == AirStage::Compute) return true;
    uint32_t next_vout = 0;
    uint32_t next_vvar = 0;
    uint32_t next_fout = 0;
    std::unordered_set<uint32_t> explicit_vvars;
    if (entry_.stage == AirStage::Vertex) {
        for (const auto &om : outputs_list) {
            if (om.kind != AirOutputKind::VertexOutput) continue;
            if (om.fc_pred_global_val_id != UINT32_MAX) {
                uint32_t pv = 1;
                if (eval_static_global_u32(om.fc_pred_global_val_id, pv) && pv == 0u) continue;
            }
            uint32_t locn = 0;
            if (parse_user_locn_tag(om.stage_io_tag, locn)) {
                explicit_vvars.insert(locn);
            }
        }
    }
    std::vector<nir_def *> clip_dists;
    std::vector<nir_def *> psize_vals;
    uint32_t psize_tid = 0;

    auto emit_one = [&](const AirOutputMeta &raw_om, const AirVal &val) -> bool {
        AirOutputMeta om = raw_om;
        if (om.fc_pred_global_val_id != UINT32_MAX) {
            uint32_t pv = 1;
            if (eval_static_global_u32(om.fc_pred_global_val_id, pv) && pv == 0u) {
                return true; // Output predicated off by Metal function constant
            }
        }
        if (om.rt_index_global_val_id != UINT32_MAX) {
            uint32_t rv = 0;
            if (!eval_static_global_u32(om.rt_index_global_val_id, rv)) {
                return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC,
                            "unable to evaluate dynamic [[color(expr)]] output index");
            }
            om.rt_index = rv;
        }
        if (om.rt_color_idx_global_val_id != UINT32_MAX) {
            uint32_t cv = 0;
            if (!eval_static_global_u32(om.rt_color_idx_global_val_id, cv)) {
                return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC,
                            "unable to evaluate dynamic [[index(expr)]] output index");
            }
            om.rt_color_idx = cv;
        }
        if (entry_.stage == AirStage::Vertex && om.kind == AirOutputKind::PointSize) {
            if (val.ssa) {
                nir_def *ps = (val.ssa->bit_size == 16) ? nir_f2f32(&b_, val.ssa) : val.ssa;
                if (ps->num_components > 1) ps = nir_channel(&b_, ps, 0);
                psize_vals.push_back(ps);
                psize_tid = val.type_id;
            }
            return true;
        }
        if (entry_.stage == AirStage::Vertex && om.kind == AirOutputKind::ClipDistance) {
            auto append_clip = [&](nir_def *cd) {
                if (!cd) return;
                if (cd->bit_size == 16) cd = nir_f2f32(&b_, cd);
                for (unsigned ci = 0; ci < cd->num_components && clip_dists.size() < 8u; ++ci) {
                    clip_dists.push_back((cd->num_components > 1) ? nir_channel(&b_, cd, ci) : cd);
                }
            };
            if (val.is_agg) {
                for (const auto &el : val.agg) append_clip(el.ssa);
            } else {
                append_clip(val.ssa);
            }
            return true;
        }
        if (!val.ssa) return true;
        nir_def *v = val.ssa;
        const uint32_t nc = v->num_components;
        const uint32_t wrmask = (1u << nc) - 1u;
        struct _nir_store_output_indices idx{};
        idx.range = 1;
        idx.write_mask = wrmask;
        idx.component = 0;
        idx.src_type = nir_alu_type_for(val.type_id);

        if (entry_.stage == AirStage::Vertex) {
            // On Adreno A6XX/A7XX, SP_VS_OUTPUT_REG has no HALF_PRECISION bit and VPC
            // interpolators are always 32-bit full registers (rN.c). Always widen <32-bit
            // VS outputs to 32-bit before store_output (v8 / #403).
            if (v->bit_size < 32u) {
                if (is_fp_type(val.type_id)) {
                    v = nir_f2f32(&b_, v);
                    idx.src_type = nir_type_float32;
                } else if (v->bit_size == 1u) {
                    v = nir_b2i32(&b_, v);
                    idx.src_type = nir_type_uint32;
                } else {
                    const bool is_signed_int =
                        starts_with(om.type_name, "char") || starts_with(om.type_name, "short");
                    v = is_signed_int ? nir_i2i32(&b_, v) : nir_u2u32(&b_, v);
                    idx.src_type = is_signed_int ? nir_type_int32 : nir_type_uint32;
                }
            }
            idx.base = static_cast<int>(next_vout++);
            if (om.kind == AirOutputKind::Position) {
                idx.io_semantics.location = VARYING_SLOT_POS;
            } else if (om.kind == AirOutputKind::PointSize) {
                idx.io_semantics.location = VARYING_SLOT_PSIZ;
            } else if (om.kind == AirOutputKind::Layer) {
                idx.io_semantics.location = VARYING_SLOT_LAYER;
            } else if (om.kind == AirOutputKind::ViewportIndex) {
                idx.io_semantics.location = VARYING_SLOT_VIEWPORT;
            } else {
                uint32_t vloc = 0;
                uint32_t parsed_locn = 0;
                if (parse_user_locn_tag(om.stage_io_tag, parsed_locn)) {
                    if (parsed_locn >= 32u) {
                        return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC,
                                    "vertex output varying location out of range: " + om.stage_io_tag);
                    }
                    vloc = parsed_locn;
                } else {
                    while (explicit_vvars.count(next_vvar)) ++next_vvar;
                    if (next_vvar >= 32u) {
                        return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC,
                                    "vertex shader exceeds 32 varying output slots");
                    }
                    vloc = next_vvar++;
                }
                idx.io_semantics.location = VARYING_SLOT_VAR0 + vloc;
                if (starts_with(om.stage_io_tag, "user(") || starts_with(om.stage_io_tag, "generated(")) {
                    meta_.output_name_by_slot[idx.io_semantics.location] = om.stage_io_tag;
                }
            }
            idx.io_semantics.num_slots = 1;
            meta_.output_compmask_by_slot[idx.io_semantics.location] = wrmask;
            _nir_build_store_output(&b_, v, nir_imm_int(&b_, 0), idx);
            b_.shader->num_outputs = std::max(b_.shader->num_outputs, static_cast<unsigned>(idx.base + 1));
            return true;
        }
        if (entry_.stage == AirStage::Fragment) {
            // Dense idx.base (0, 1, 2, ...) prevents zero-initialized slot holes whose slot==0
            // collides with FRAG_RESULT_DEPTH (0) inside ir3_find_output_regid()!
            if (om.kind == AirOutputKind::RenderTarget) {
                idx.base = static_cast<int>(next_fout++);
                idx.io_semantics.location = FRAG_RESULT_DATA0 + om.rt_index;
                idx.io_semantics.dual_source_blend_index = om.rt_color_idx;
            } else if (om.kind == AirOutputKind::Depth) {
                idx.base = static_cast<int>(next_fout++);
                idx.io_semantics.location = FRAG_RESULT_DEPTH;
            } else if (om.kind == AirOutputKind::SampleMask) {
                idx.base = static_cast<int>(next_fout++);
                idx.io_semantics.location = FRAG_RESULT_SAMPLE_MASK;
            } else if (om.kind == AirOutputKind::Stencil) {
                idx.base = static_cast<int>(next_fout++);
                idx.io_semantics.location = FRAG_RESULT_STENCIL;
            } else {
                return true;
            }
            idx.io_semantics.num_slots = 1;
            meta_.output_compmask_by_slot[idx.io_semantics.location] = wrmask;
            _nir_build_store_output(&b_, v, nir_imm_int(&b_, 0), idx);
            b_.shader->num_outputs = std::max(b_.shader->num_outputs, static_cast<unsigned>(idx.base + 1));
            return true;
        }
        return true;
    };

    if (ret_val.is_agg) {
        for (const auto &om : outputs_list) {
            if (om.struct_elem_index < ret_val.agg.size()) {
                if (!emit_one(om, ret_val.agg[om.struct_elem_index])) return false;
            }
        }
    } else if (!outputs_list.empty()) {
        if (!emit_one(outputs_list[0], ret_val)) return false;
    }

    if (entry_.stage == AirStage::Vertex && !psize_vals.empty()) {
        // Coalesce multiple [[point_size]] struct fields (e.g., QuartzCore point_size_per +
        // point_size_lin) into a single VARYING_SLOT_PSIZ output!
        nir_def *ps = psize_vals[0];
        for (size_t pi = 1; pi < psize_vals.size(); ++pi) {
            nir_def *cand = psize_vals[pi];
            ps = nir_bcsel(&b_, nir_flt(&b_, nir_imm_float(&b_, 0.0f), ps), ps, cand);
        }
        struct _nir_store_output_indices idx{};
        idx.base = static_cast<int>(next_vout++);
        idx.range = 1;
        idx.write_mask = 0x1u;
        idx.component = 0;
        idx.src_type = psize_tid ? nir_alu_type_for(psize_tid) : nir_type_float32;
        idx.io_semantics.location = VARYING_SLOT_PSIZ;
        idx.io_semantics.num_slots = 1;
        meta_.output_compmask_by_slot[VARYING_SLOT_PSIZ] = 0x1u;
        _nir_build_store_output(&b_, ps, nir_imm_int(&b_, 0), idx);
        b_.shader->num_outputs = std::max(b_.shader->num_outputs, static_cast<unsigned>(idx.base + 1));
    }

    if (entry_.stage == AirStage::Vertex && !clip_dists.empty()) {
        const uint32_t total_clips = static_cast<uint32_t>(std::min<size_t>(clip_dists.size(), 8u));
        b_.shader->info.clip_distance_array_size = static_cast<uint8_t>(total_clips);
        for (uint32_t grp = 0; grp * 4u < total_clips; ++grp) {
            const uint32_t cnt = std::min<uint32_t>(4u, total_clips - grp * 4u);
            nir_def *vec = (cnt == 1u) ? clip_dists[grp * 4u] : nir_vec(&b_, &clip_dists[grp * 4u], cnt);
            const uint32_t wrmask = (1u << cnt) - 1u;
            struct _nir_store_output_indices idx{};
            idx.base = static_cast<int>(next_vout++);
            idx.range = 1;
            idx.write_mask = wrmask;
            idx.component = 0;
            idx.src_type = nir_type_float32;
            idx.io_semantics.location = (grp == 0u) ? VARYING_SLOT_CLIP_DIST0 : VARYING_SLOT_CLIP_DIST1;
            idx.io_semantics.num_slots = 1;
            meta_.output_compmask_by_slot[idx.io_semantics.location] = wrmask;
            _nir_build_store_output(&b_, vec, nir_imm_int(&b_, 0), idx);
            b_.shader->num_outputs = std::max(b_.shader->num_outputs, static_cast<unsigned>(idx.base + 1));
        }
    }
    return true;
}


bool AirToNirLowerer::lower_non_term_inst(const AirFunction &fn,
                         const AirInst &inst,
                         std::unordered_map<uint32_t, AirVal> &vals) {
    if (!bf16_lowering_enabled()) {
        if (type_uses_bfloat(inst.type_id) || (inst.aux_type_id != 0u && type_uses_bfloat(inst.aux_type_id))) {
            return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "unsupported LLVM bfloat instruction (BF16 lowering not implemented)");
        }
        for (uint32_t op_id : inst.operands) {
            auto vit = vals.find(op_id);
            if (vit != vals.end()) {
                if (type_uses_bfloat(vit->second.type_id)) {
                    return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "unsupported LLVM bfloat operand (BF16 lowering not implemented)");
                }
            } else if (const AirConstant *mc = cur_mod_->lookup_constant(&fn, op_id)) {
                if (type_uses_bfloat(mc->type_id)) {
                    return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "unsupported LLVM bfloat constant operand (BF16 lowering not implemented)");
                }
            }
        }
    }
    b_.fp_math_ctrl = (inst.flags != 0 || cur_mod_->fast_math_enabled) ? nir_fp_fast_math : nir_fp_exact;
    AirVal res;
    res.type_id = inst.type_id;
    auto fail_missing_ssa = [&](const char *opn, const AirVal &lhs, uint32_t lid,
                                const AirVal &rhs, uint32_t rid) -> bool {
        char msg[256];
        std::snprintf(msg, sizeof(msg),
                      "%s(opc=%u) missing SSA: lhs(id=%u,ty=%u,ptr=%d,agg=%zu) rhs(id=%u,ty=%u,ptr=%d,agg=%zu)",
                      opn, inst.opcode, lid, lhs.type_id, lhs.is_ptr ? 1 : 0, lhs.agg.size(),
                      rid, rhs.type_id, rhs.is_ptr ? 1 : 0, rhs.agg.size());
        return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, msg);
    };

    switch (inst.kind) {
        case InstKind::Phi:
            // Handled by CFG phi temp variables!
            return true;
        case InstKind::BinOp: {
            AirVal lv = get_val(fn, vals, inst.operands[0]);
            AirVal rv = get_val(fn, vals, inst.operands[1]);
            unwrap_ssa_operand(lv, inst.type_id);
            unwrap_ssa_operand(rv, inst.type_id);
            if (!lv.ssa || !rv.ssa)
                return fail_missing_ssa("BinOp", lv, inst.operands[0], rv, inst.operands[1]);
            nir_def *a = lv.ssa, *c = rv.ssa;
            const bool bf16 = bf16_lowering_enabled() && is_bf16_type(inst.type_id);
            const bool fp = is_fp_type(inst.type_id) || bf16;
            if (fp) {
                if (bf16) { a = bf16_to_f32(a); c = bf16_to_f32(c); }
                switch (inst.opcode) {
                    case 0: res.ssa = nir_fadd(&b_, a, c); break;
                    case 1: res.ssa = nir_fsub(&b_, a, c); break;
                    case 2: res.ssa = nir_fmul(&b_, a, c); break;
                    case 3: case 4: res.ssa = nir_fdiv(&b_, a, c); break;
                    case 5: case 6: res.ssa = nir_frem(&b_, a, c); break;
                    default: return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "unsupported FP BinOp " + std::to_string(inst.opcode));
                }
                if (bf16 && res.ssa) res.ssa = f32_to_bf16(res.ssa);
            } else {
                switch (inst.opcode) {
                    case 0:  res.ssa = nir_iadd(&b_, a, c); break;
                    case 1:  res.ssa = nir_isub(&b_, a, c); break;
                    case 2:  res.ssa = nir_imul(&b_, a, c); break;
                    case 3:  res.ssa = nir_udiv(&b_, a, c); break;
                    case 4:  res.ssa = nir_idiv(&b_, a, c); break;
                    case 5:  res.ssa = nir_umod(&b_, a, c); break;
                    case 6:  res.ssa = nir_irem(&b_, a, c); break;
                    case 7:  res.ssa = nir_ishl(&b_, a, as_u32(c)); break;
                    case 8:  res.ssa = nir_ushr(&b_, a, as_u32(c)); break;
                    case 9:  res.ssa = nir_ishr(&b_, a, as_u32(c)); break;
                    case 10: res.ssa = nir_iand(&b_, a, c); break;
                    case 11: res.ssa = nir_ior(&b_, a, c); break;
                    case 12: res.ssa = nir_ixor(&b_, a, c); break;
                    default: return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "unsupported Int BinOp " + std::to_string(inst.opcode));
                }
            }
            vals[inst.value_id] = std::move(res);
            return true;
        }
        case InstKind::UnOp: {
            AirVal av = get_val(fn, vals, inst.operands[0]);
            unwrap_ssa_operand(av, inst.type_id);
            AirVal missing_rhs{};
            if (!av.ssa) return fail_missing_ssa("UnOp", av, inst.operands[0], missing_rhs, 0u);
            if (inst.opcode == 0) {
                if (bf16_lowering_enabled() && is_bf16_type(inst.type_id)) {
                    res.ssa = nir_ixor(&b_, av.ssa, nir_imm_intN_t(&b_, 0x8000u, 16));
                } else {
                    res.ssa = nir_fneg(&b_, av.ssa);
                }
                vals[inst.value_id] = std::move(res);
                return true;
            }
            return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "unsupported UnOp " + std::to_string(inst.opcode));
        }
        case InstKind::Cast: {
            AirVal sv = get_val(fn, vals, inst.operands[0]);
            if (!lower_cast_val(sv, inst.type_id, inst.opcode, res)) return false;
            vals[inst.value_id] = std::move(res);
            return true;
        }
        case InstKind::Cmp: {
            AirVal lv = get_val(fn, vals, inst.operands[0]);
            AirVal rv = get_val(fn, vals, inst.operands[1]);
            auto adapt_cmp_result = [&](nir_def *r) -> nir_def * {
                if (!r) return nullptr;
                uint32_t nc = 1, bs = 32;
                bool fp = false;
                if (!get_vec_info(inst.type_id, nc, bs, fp)) return r;
                if (bs == 1u) {
                    return r;
                }
                if (r->bit_size == 1u) return nir_b2iN(&b_, r, bs);
                if (r->bit_size != bs) return nir_u2uN(&b_, r, bs);
                return r;
            };
            auto cmp_i64_by_opcode = [&](nir_def *aa, nir_def *cc, uint32_t opc) -> nir_def * {
                switch (opc) {
                    case 32: return nir_ieq(&b_, aa, cc);
                    case 33: return nir_ine(&b_, aa, cc);
                    case 34: return nir_ult(&b_, cc, aa);
                    case 35: return nir_uge(&b_, aa, cc);
                    case 36: return nir_ult(&b_, aa, cc);
                    case 37: return nir_uge(&b_, cc, aa);
                    case 38: return nir_ilt(&b_, cc, aa);
                    case 39: return nir_ige(&b_, aa, cc);
                    case 40: return nir_ilt(&b_, aa, cc);
                    case 41: return nir_ige(&b_, cc, aa);
                    default: return nullptr;
                }
            };
            if (lv.is_ptr || rv.is_ptr) {
                if (lv.is_ptr && rv.is_ptr) {
                // B1-P0.4: Check null_tex_cond FIRST before recursing into Selected leaves!
                auto ptr_is_null = [&](auto &self, const PointerRef &p) -> nir_def * {
                    if (p.null_tex_cond) return p.null_tex_cond;
                    switch (p.kind) {
                        case PtrKind::Invalid:
                            return nir_imm_true(&b_);
                        case PtrKind::Texture:
                            return nir_imm_bool(&b_, p.is_null_tex);
                        case PtrKind::GlobalAddr:
                            return nir_ieq_imm(&b_, effective_global_va(p), 0);
                        case PtrKind::DeviceBuffer:
                        case PtrKind::ConstantBuffer:
                        case PtrKind::ArgumentBuffer: {
                            if (nir_def *va = materialize_buffer_va(p)) {
                                return nir_ieq_imm(&b_, va, 0);
                            }
                            if (p.kind == PtrKind::DeviceBuffer) {
                                // Graphics stages (VS/FS) do not carry compute's __nm_buf_va_table,
                                // while NativeAdrenoMetalV2 zeroes unbound DeviceBuffer descriptors
                                // (Turnip null SSBO) and packs bound DeviceBuffers with elements >= 1.
                                // resinfo.b (get_ssbo_size) returns 0 iff the slot is unbound/null.
                                if (opts_.bindless) meta_.uses_bindless = true;
                                nir_def *buf = opts_.bindless
                                                   ? make_bindless_handle(stage_desc_set(), p.desc_slot)
                                                   : nir_imm_int(&b_, static_cast<int>(p.metal_index));
                                struct _nir_get_ssbo_size_indices sidx{};
                                nir_def *sz = _nir_build_get_ssbo_size(&b_, 32, buf, sidx);
                                return nir_ieq_imm(&b_, sz, 0);
                            }
                            return nullptr;
                        }
                        case PtrKind::LocalAlloca:
                        case PtrKind::ConstGlobalData:
                        case PtrKind::FuncConstGlobal:
                        case PtrKind::FunctionRef:
                        case PtrKind::Sampler:
                        case PtrKind::InlineSampler:
                        case PtrKind::ThreadgroupBuffer:
                        case PtrKind::VisibleFuncTable:
                        case PtrKind::BufferArray:
                            return nir_imm_false(&b_);
                        case PtrKind::Selected: {
                            if (!p.sel_cond || !p.sel_true || !p.sel_false) return nullptr;
                            nir_def *tn = self(self, *p.sel_true);
                            nir_def *fn_c = self(self, *p.sel_false);
                            if (!tn || !fn_c) return nullptr;
                            return nir_bcsel(&b_, p.sel_cond, tn, fn_c);
                        }
                        default:
                            return nullptr;
                    }
                };
                if (inst.opcode == 32 || inst.opcode == 33) {
                    const bool is_ne = (inst.opcode == 33);
                    auto cmp_ptrs_eq = [&](auto &self, const PointerRef &a, const PointerRef &b) -> nir_def * {
                        if (a.kind == PtrKind::Invalid && b.kind == PtrKind::Invalid) {
                            return nir_imm_true(&b_);
                        }
                        if (a.kind == PtrKind::Invalid) return ptr_is_null(ptr_is_null, b);
                        if (b.kind == PtrKind::Invalid) return ptr_is_null(ptr_is_null, a);
                        if (a.kind == PtrKind::Selected && a.sel_cond && a.sel_true && a.sel_false) {
                            PointerRef at = *a.sel_true, af = *a.sel_false;
                            if (!at.byte_offset) at.byte_offset = a.byte_offset;
                            if (!af.byte_offset) af.byte_offset = a.byte_offset;
                            nir_def *te = self(self, at, b);
                            nir_def *fe = self(self, af, b);
                            if (!te || !fe) return nullptr;
                            nir_def *sel = nir_bcsel(&b_, a.sel_cond, te, fe);
                            if (a.null_tex_cond) {
                                nir_def *bn = ptr_is_null(ptr_is_null, b);
                                if (!bn) return nullptr;
                                sel = nir_bcsel(&b_, a.null_tex_cond, bn, sel);
                            }
                            return sel;
                        }
                        if (b.kind == PtrKind::Selected && b.sel_cond && b.sel_true && b.sel_false) {
                            PointerRef bt = *b.sel_true, bf = *b.sel_false;
                            if (!bt.byte_offset) bt.byte_offset = b.byte_offset;
                            if (!bf.byte_offset) bf.byte_offset = b.byte_offset;
                            nir_def *te = self(self, a, bt);
                            nir_def *fe = self(self, a, bf);
                            if (!te || !fe) return nullptr;
                            nir_def *sel = nir_bcsel(&b_, b.sel_cond, te, fe);
                            if (b.null_tex_cond) {
                                nir_def *an = ptr_is_null(ptr_is_null, a);
                                if (!an) return nullptr;
                                sel = nir_bcsel(&b_, b.null_tex_cond, an, sel);
                            }
                            return sel;
                        }
                        nir_def *base_eq = nullptr;
                        if (a.kind == PtrKind::GlobalAddr && b.kind == PtrKind::GlobalAddr) {
                            base_eq = nir_ieq(&b_, effective_global_va(a), effective_global_va(b));
                        } else if (ptr_same_storage_base(a, b)) {
                            nir_def *lo = a.byte_offset ? a.byte_offset : nir_imm_int(&b_, 0);
                            nir_def *ro = b.byte_offset ? b.byte_offset : nir_imm_int(&b_, 0);
                            base_eq = nir_ieq(&b_, lo, ro);
                        } else if (can_materialize_buffer_va(a) && can_materialize_buffer_va(b)) {
                            nir_def *va_a = materialize_buffer_va(a);
                            nir_def *va_b = materialize_buffer_va(b);
                            if (va_a && va_b) {
                                base_eq = nir_ieq(&b_, va_a, va_b);
                            }
                        } else if ((a.kind == PtrKind::LocalAlloca && b.kind == PtrKind::LocalAlloca &&
                                    a.local_var && b.local_var && a.local_var != b.local_var) ||
                                   (a.kind == PtrKind::ConstGlobalData && b.kind == PtrKind::ConstGlobalData &&
                                    a.metal_index != b.metal_index) ||
                                   (a.kind == PtrKind::LocalAlloca && b.kind != PtrKind::LocalAlloca) ||
                                   (b.kind == PtrKind::LocalAlloca && a.kind != PtrKind::LocalAlloca)) {
                            base_eq = nir_imm_false(&b_);
                        }
                        if (!base_eq) return nullptr;
                        if (a.null_tex_cond || b.null_tex_cond) {
                            nir_def *an = a.null_tex_cond ? a.null_tex_cond : nir_imm_false(&b_);
                            nir_def *bn = b.null_tex_cond ? b.null_tex_cond : nir_imm_false(&b_);
                            nir_def *both_null = nir_iand(&b_, an, bn);
                            nir_def *either_null = nir_ior(&b_, an, bn);
                            return nir_bcsel(&b_, either_null, both_null, base_eq);
                        }
                        return base_eq;
                    };
                    if (nir_def *eq = cmp_ptrs_eq(cmp_ptrs_eq, lv.ptr, rv.ptr)) {
                        res.ssa = is_ne ? nir_inot(&b_, eq) : eq;
                        res.ssa = adapt_cmp_result(res.ssa);
                        vals[inst.value_id] = std::move(res);
                        return true;
                    }
                }
                if (inst.opcode >= 34 && inst.opcode <= 41 &&
                    (ptr_same_storage_base(lv.ptr, rv.ptr) ||
                     (can_materialize_buffer_va(lv.ptr) && can_materialize_buffer_va(rv.ptr)))) {
                    nir_def *lo = nullptr;
                    nir_def *ro = nullptr;
                    if (ptr_same_storage_base(lv.ptr, rv.ptr)) {
                        lo = lv.ptr.byte_offset ? lv.ptr.byte_offset : nir_imm_int(&b_, 0);
                        ro = rv.ptr.byte_offset ? rv.ptr.byte_offset : nir_imm_int(&b_, 0);
                    } else {
                        lo = materialize_buffer_va(lv.ptr);
                        ro = materialize_buffer_va(rv.ptr);
                    }
                    if (lo && ro) {
                        switch (inst.opcode) {
                            case 34: res.ssa = nir_ult(&b_, ro, lo); break;
                            case 35: res.ssa = nir_uge(&b_, lo, ro); break;
                            case 36: res.ssa = nir_ult(&b_, lo, ro); break;
                            case 37: res.ssa = nir_uge(&b_, ro, lo); break;
                            case 38: res.ssa = nir_ilt(&b_, ro, lo); break;
                            case 39: res.ssa = nir_ige(&b_, lo, ro); break;
                            case 40: res.ssa = nir_ilt(&b_, lo, ro); break;
                            case 41: res.ssa = nir_ige(&b_, ro, lo); break;
                            default: break;
                        }
                        res.ssa = adapt_cmp_result(res.ssa);
                        vals[inst.value_id] = std::move(res);
                        return true;
                    }
                }
                    nir_def *la = materialize_ptr_as_u64(lv);
                    nir_def *ra = materialize_ptr_as_u64(rv);
                    if (la && ra) {
                        nir_def *lr = cmp_i64_by_opcode(la, ra, inst.opcode);
                        if (lr) {
                            res.ssa = adapt_cmp_result(lr);
                            vals[inst.value_id] = std::move(res);
                            return true;
                        }
                    }
                } else {
                    AirVal pv = lv.is_ptr ? lv : rv;
                    AirVal sv = lv.is_ptr ? rv : lv;
                    if (!sv.ssa) unwrap_ssa_operand(sv, inst.type_id);
                    uint64_t zval = 0;
                    const bool sv_is_zero = sv.ssa && eval_const_u64(sv.ssa, zval) && zval == 0;
                    if (sv_is_zero && (inst.opcode == 32 || inst.opcode == 33)) {
                        bool statically_nonnull = false;
                        switch (pv.ptr.kind) {
                            case PtrKind::LocalAlloca:
                            case PtrKind::ConstGlobalData:
                            case PtrKind::FuncConstGlobal:
                            case PtrKind::FunctionRef:
                            case PtrKind::ThreadgroupBuffer:
                            case PtrKind::InlineSampler:
                                statically_nonnull = !pv.ptr.is_null_or_dead_const;
                                break;
                            default:
                                break;
                        }
                        nir_def *va = materialize_ptr_as_u64(pv);
                        nir_def *eq = nullptr;
                        if (statically_nonnull) eq = nir_imm_false(&b_);
                        else if (va) eq = nir_ieq_imm(&b_, va, 0);
                        if (eq) {
                            res.ssa = (inst.opcode == 33) ? nir_inot(&b_, eq) : eq;
                            res.ssa = adapt_cmp_result(res.ssa);
                            vals[inst.value_id] = std::move(res);
                            return true;
                        }
                    }
                    auto as_u64_or_null = [&](const AirVal &v, nir_def *&out) {
                        if (v.is_ptr) {
                            out = materialize_ptr_as_u64(v);
                        } else if (v.ssa) {
                            out = (v.ssa->bit_size == 64) ? v.ssa
                                : (v.ssa->bit_size == 1 ? nir_b2iN(&b_, v.ssa, 64)
                                                        : nir_u2u64(&b_, v.ssa));
                        } else {
                            out = nullptr;
                        }
                    };
                    nir_def *l64 = nullptr, *r64 = nullptr;
                    as_u64_or_null(lv, l64);
                    as_u64_or_null(rv, r64);
                    if (l64 && r64) {
                        nir_def *lr = cmp_i64_by_opcode(l64, r64, inst.opcode);
                        if (lr) {
                            res.ssa = adapt_cmp_result(lr);
                            vals[inst.value_id] = std::move(res);
                            return true;
                        }
                    }
                }
            }
            if (!lv.ssa || !rv.ssa) return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "Cmp missing SSA operand");
            nir_def *a = lv.ssa, *c = rv.ssa;
            if (bf16_lowering_enabled() && inst.opcode <= 15u &&
                (is_bf16_type(lv.type_id) || is_bf16_type(rv.type_id))) {
                a = bf16_to_f32(a);
                c = bf16_to_f32(c);
            }
            const uint32_t nc = a->num_components;
            switch (inst.opcode) {
                case 0:  res.ssa = nir_imm_zero(&b_, nc, 1); break;
                case 1:  res.ssa = nir_feq(&b_, a, c); break;
                case 2:  res.ssa = nir_flt(&b_, c, a); break;
                case 3:  res.ssa = nir_fge(&b_, a, c); break;
                case 4:  res.ssa = nir_flt(&b_, a, c); break;
                case 5:  res.ssa = nir_fge(&b_, c, a); break;
                case 6:  res.ssa = nir_iand(&b_, nir_fneu(&b_, a, c), nir_iand(&b_, nir_feq(&b_, a, a), nir_feq(&b_, c, c))); break;
                case 7:  res.ssa = nir_iand(&b_, nir_feq(&b_, a, a), nir_feq(&b_, c, c)); break;
                case 8:  res.ssa = nir_ior(&b_, nir_fneu(&b_, a, a), nir_fneu(&b_, c, c)); break;
                case 9:  res.ssa = nir_ior(&b_, nir_feq(&b_, a, c), nir_ior(&b_, nir_fneu(&b_, a, a), nir_fneu(&b_, c, c))); break;
                case 10: res.ssa = nir_inot(&b_, nir_fge(&b_, c, a)); break;
                case 11: res.ssa = nir_inot(&b_, nir_flt(&b_, a, c)); break;
                case 12: res.ssa = nir_inot(&b_, nir_fge(&b_, a, c)); break;
                case 13: res.ssa = nir_inot(&b_, nir_flt(&b_, c, a)); break;
                case 14: res.ssa = nir_fneu(&b_, a, c); break;
                case 15: res.ssa = nir_imm_true(&b_); break;
                case 32: res.ssa = nir_ieq(&b_, a, c); break;
                case 33: res.ssa = nir_ine(&b_, a, c); break;
                case 34: res.ssa = nir_ult(&b_, c, a); break;
                case 35: res.ssa = nir_uge(&b_, a, c); break;
                case 36: res.ssa = nir_ult(&b_, a, c); break;
                case 37: res.ssa = nir_uge(&b_, c, a); break;
                case 38: res.ssa = nir_ilt(&b_, c, a); break;
                case 39: res.ssa = nir_ige(&b_, a, c); break;
                case 40: res.ssa = nir_ilt(&b_, a, c); break;
                case 41: res.ssa = nir_ige(&b_, c, a); break;
                default: return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "unsupported Cmp predicate " + std::to_string(inst.opcode));
            }
            res.ssa = adapt_cmp_result(res.ssa);
            vals[inst.value_id] = std::move(res);
            return true;
        }
        case InstKind::Select: {
            AirVal cv = get_val(fn, vals, inst.operands[0]);
            AirVal tv = get_val(fn, vals, inst.operands[1]);
            AirVal fv = get_val(fn, vals, inst.operands[2]);
            unwrap_ssa_operand(cv, 0u);
            if (!cv.ssa) return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "Select missing cond");
            if (cv.ssa->bit_size != 1u) cv.ssa = nir_i2b(&b_, cv.ssa);
            auto select_air_val = [&](auto &self, nir_def *cond, const AirVal &tval,
                                      const AirVal &fval, AirVal &out_v) -> bool {
                out_v = AirVal{};
                out_v.type_id = tval.type_id ? tval.type_id : fval.type_id;
                bool bval = false;
                if (eval_const_bool(cond, bval)) {
                    out_v = bval ? tval : fval;
                    return true;
                }
                if (tval.is_ptr && fval.is_ptr) {
                    if (tval.ptr.kind == PtrKind::Texture && fval.ptr.kind == PtrKind::Texture &&
                        (tval.ptr.is_null_tex || fval.ptr.is_null_tex)) {
                        out_v = tval.ptr.is_null_tex ? fval : tval;
                        nir_def *tn = tval.ptr.null_tex_cond ? tval.ptr.null_tex_cond : nir_imm_bool(&b_, tval.ptr.is_null_tex);
                        nir_def *fn_c = fval.ptr.null_tex_cond ? fval.ptr.null_tex_cond : nir_imm_bool(&b_, fval.ptr.is_null_tex);
                        out_v.ptr.is_null_tex = tval.ptr.is_null_tex && fval.ptr.is_null_tex;
                        out_v.ptr.null_tex_cond = nir_bcsel(&b_, cond, tn, fn_c);
                        return true;
                    }
                    if (tval.ptr.kind == PtrKind::Invalid && fval.ptr.kind == PtrKind::Invalid) {
                        out_v = tval;
                        return true;
                    }
                    if (tval.ptr.kind == PtrKind::GlobalAddr && fval.ptr.kind == PtrKind::GlobalAddr) {
                        out_v = tval;
                        out_v.ptr.global_va = nir_bcsel(&b_, cond, effective_global_va(tval.ptr), effective_global_va(fval.ptr));
                        out_v.ptr.byte_offset = nir_imm_int(&b_, 0);
                        out_v.ptr.null_tex_cond = nullptr;
                        out_v.ptr.is_constant_space = (tval.ptr.is_constant_space && fval.ptr.is_constant_space);
                        return true;
                    }
                    if (tval.ptr.kind == PtrKind::GlobalAddr && fval.ptr.kind == PtrKind::Invalid) {
                        out_v = tval;
                        out_v.ptr.global_va = nir_bcsel(&b_, cond, effective_global_va(tval.ptr), nir_imm_int64(&b_, 0));
                        out_v.ptr.byte_offset = nir_imm_int(&b_, 0);
                        out_v.ptr.null_tex_cond = nullptr;
                        return true;
                    }
                    if (fval.ptr.kind == PtrKind::GlobalAddr && tval.ptr.kind == PtrKind::Invalid) {
                        out_v = fval;
                        out_v.ptr.global_va = nir_bcsel(&b_, cond, nir_imm_int64(&b_, 0), effective_global_va(fval.ptr));
                        out_v.ptr.byte_offset = nir_imm_int(&b_, 0);
                        out_v.ptr.null_tex_cond = nullptr;
                        return true;
                    }
                    // Preserve nullability for `c ? nullptr : &x` and `c ? &x : nullptr`!
                    if (tval.ptr.kind == PtrKind::Invalid && fval.ptr.kind != PtrKind::Invalid) {
                        out_v = fval;
                        nir_def *fn_c = fval.ptr.null_tex_cond ? fval.ptr.null_tex_cond : nir_imm_bool(&b_, fval.ptr.is_null_tex);
                        out_v.ptr.null_tex_cond = nir_bcsel(&b_, cond, nir_imm_true(&b_), fn_c);
                        return true;
                    }
                    if (fval.ptr.kind == PtrKind::Invalid && tval.ptr.kind != PtrKind::Invalid) {
                        out_v = tval;
                        nir_def *tn = tval.ptr.null_tex_cond ? tval.ptr.null_tex_cond : nir_imm_bool(&b_, tval.ptr.is_null_tex);
                        out_v.ptr.null_tex_cond = nir_bcsel(&b_, cond, tn, nir_imm_true(&b_));
                        return true;
                    }
                    // B1-P0.3: Use combine_selected_ptrs() so distinct Selected trees/ArgBufs never collapse
                    // and GlobalAddr/byte_offset/null_tex_cond are all consistently combined.
                    out_v.is_ptr = true;
                    out_v.ptr = combine_selected_ptrs(cond, tval.ptr, fval.ptr, tval.ptr.pointee_tid);
                    return true;
                }
                if (tval.is_ptr || fval.is_ptr) {
                    auto to_u64 = [&](const AirVal &v) -> nir_def * {
                        if (v.is_ptr) return materialize_ptr_as_u64(v);
                        if (v.ssa) {
                            if (v.ssa->bit_size == 64) return v.ssa;
                            if (v.ssa->bit_size == 1) return nir_b2iN(&b_, v.ssa, 64);
                            return nir_u2u64(&b_, v.ssa);
                        }
                        return nullptr;
                    };
                    nir_def *ts = to_u64(tval);
                    nir_def *fs = to_u64(fval);
                    if (!ts || !fs) return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "Select missing SSA operands");
                    out_v.ssa = nir_bcsel(&b_, cond, ts, fs);
                    return true;
                }
                if (tval.is_agg && fval.is_agg && tval.agg.size() == fval.agg.size()) {
                    out_v.is_agg = true;
                    out_v.agg.resize(tval.agg.size());
                    for (size_t fi = 0; fi < tval.agg.size(); ++fi) {
                        if (!self(self, cond, tval.agg[fi], fval.agg[fi], out_v.agg[fi])) return false;
                    }
                    return true;
                }
                AirVal tun = tval;
                AirVal fun = fval;
                unwrap_ssa_operand(tun, out_v.type_id);
                unwrap_ssa_operand(fun, out_v.type_id);
                if (!tun.ssa || !fun.ssa) {
                    char smsg[256];
                    std::snprintf(smsg, sizeof(smsg),
                                  "Select missing SSA operands: t(id=0,ty=%u,ptr=%d,agg=%zu) f(id=0,ty=%u,ptr=%d,agg=%zu)",
                                  tun.type_id, tun.is_ptr ? 1 : 0, tun.agg.size(),
                                  fun.type_id, fun.is_ptr ? 1 : 0, fun.agg.size());
                    return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, smsg);
                }
                nir_def *ts = tun.ssa;
                nir_def *fs = fun.ssa;
                if (ts->bit_size != fs->bit_size) {
                    const uint32_t target_bs = std::max(ts->bit_size, fs->bit_size);
                    auto coerce_bs = [&](nir_def *v) -> nir_def * {
                        if (v->bit_size == target_bs) return v;
                        if (v->bit_size == 1u) return nir_b2iN(&b_, v, target_bs);
                        if (target_bs == 1u) return nir_ine_imm(&b_, v, 0);
                        return nir_u2uN(&b_, v, target_bs);
                    };
                    ts = coerce_bs(ts);
                    fs = coerce_bs(fs);
                }
                out_v.ssa = nir_bcsel(&b_, cond, ts, fs);
                return true;
            };
            if (!select_air_val(select_air_val, cv.ssa, tv, fv, res)) return false;
            vals[inst.value_id] = std::move(res);
            return true;
        }
        case InstKind::ExtractElement: {
            AirVal vv = get_val(fn, vals, inst.operands[0]);
            AirVal iv = get_val(fn, vals, inst.operands[1]);
            if (!vv.ssa || !iv.ssa) return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "ExtractElement missing operands");
            const AirConstant *ic = cur_mod_->lookup_constant(&fn, inst.operands[1]);
            if (ic && ic->kind == ValueKind::ConstInt && ic->int_val < vv.ssa->num_components) {
                res.ssa = nir_channel(&b_, vv.ssa, static_cast<unsigned>(ic->int_val));
            } else if (ic && ic->kind == ValueKind::ConstNull) {
                res.ssa = nir_channel(&b_, vv.ssa, 0);
            } else {
                res.ssa = nir_vector_extract(&b_, vv.ssa, as_u32(iv.ssa));
            }
            vals[inst.value_id] = std::move(res);
            return true;
        }
        case InstKind::InsertElement: {
            AirVal vv = get_val(fn, vals, inst.operands[0]);
            AirVal ev = get_val(fn, vals, inst.operands[1]);
            AirVal iv = get_val(fn, vals, inst.operands[2]);
            if (!vv.ssa || !ev.ssa || !iv.ssa) return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "InsertElement missing operands");
            const AirConstant *ic = cur_mod_->lookup_constant(&fn, inst.operands[2]);
            if (ic && (ic->kind == ValueKind::ConstInt || ic->kind == ValueKind::ConstNull)) {
                const uint32_t lane = (ic->kind == ValueKind::ConstInt) ? static_cast<uint32_t>(ic->int_val) : 0u;
                res.ssa = nir_vector_insert_imm(&b_, vv.ssa, ev.ssa, lane);
            } else {
                res.ssa = nir_vector_insert(&b_, vv.ssa, ev.ssa, as_u32(iv.ssa));
            }
            vals[inst.value_id] = std::move(res);
            return true;
        }
        case InstKind::ShuffleVector: {
            AirVal v1 = get_val(fn, vals, inst.operands[0]);
            AirVal v2 = get_val(fn, vals, inst.operands[1]);
            if (!v1.ssa) return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "ShuffleVector missing v1");
            const AirConstant *mc = cur_mod_->lookup_constant(&fn, inst.operands[2]);
            const uint32_t n1 = v1.ssa->num_components;
            const uint32_t bs = v1.ssa->bit_size;
            uint32_t out_n = 1;
            if (inst.type_id < cur_mod_->types.size() && cur_mod_->types[inst.type_id].kind == TypeKind::Vector) {
                out_n = static_cast<uint32_t>(cur_mod_->types[inst.type_id].count);
            }
            nir_def *lanes[16];
            for (uint32_t i = 0; i < out_n && i < 16; ++i) {
                int64_t idx = 0;
                bool is_undef = false;
                if (!mc || mc->kind == ValueKind::ConstNull) {
                    idx = 0;
                } else if (mc->kind == ValueKind::ConstUndef || mc->kind == ValueKind::ConstPoison) {
                    is_undef = true;
                } else if (mc->kind == ValueKind::ConstDataSeq && i < mc->data.size()) {
                    idx = static_cast<int32_t>(mc->data[i]);
                } else if (mc->kind == ValueKind::ConstAggregate && i < mc->elems.size()) {
                    const AirConstant *ec = cur_mod_->lookup_constant(&fn, mc->elems[i]);
                    if (!ec || ec->kind == ValueKind::ConstNull) idx = 0;
                    else if (ec->kind == ValueKind::ConstInt) idx = static_cast<int32_t>(ec->int_val);
                    else is_undef = true;
                }
                if (is_undef || idx < 0) {
                    lanes[i] = nir_undef(&b_, 1, bs);
                } else if (static_cast<uint32_t>(idx) < n1) {
                    lanes[i] = nir_channel(&b_, v1.ssa, static_cast<unsigned>(idx));
                } else if (v2.ssa && static_cast<uint32_t>(idx) - n1 < v2.ssa->num_components) {
                    lanes[i] = nir_channel(&b_, v2.ssa, static_cast<unsigned>(idx) - n1);
                } else {
                    lanes[i] = nir_undef(&b_, 1, bs);
                }
            }
            res.ssa = (out_n == 1) ? lanes[0] : nir_vec(&b_, lanes, out_n);
            vals[inst.value_id] = std::move(res);
            return true;
        }
        case InstKind::ExtractValue: {
            AirVal cur = get_val(fn, vals, inst.operands[0]);
            for (uint32_t idx : inst.indices) {
                if (!cur.is_agg || idx >= cur.agg.size()) {
                    return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "ExtractValue index out of range");
                }
                AirVal next = std::move(cur.agg[idx]);
                cur = std::move(next);
            }
            vals[inst.value_id] = std::move(cur);
            return true;
        }
        case InstKind::InsertValue: {
            AirVal agg = get_val(fn, vals, inst.operands[0]);
            AirVal ins = get_val(fn, vals, inst.operands[1]);
            if (!agg.is_agg) agg = make_zero_val(inst.type_id);
            AirVal *cur = &agg;
            for (size_t k = 0; k < inst.indices.size(); ++k) {
                const uint32_t idx = inst.indices[k];
                if (!cur->is_agg || idx >= cur->agg.size()) {
                    return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "InsertValue index out of range");
                }
                cur = &cur->agg[idx];
            }
            *cur = std::move(ins);
            vals[inst.value_id] = std::move(agg);
            return true;
        }
        case InstKind::Alloca: {
            const uint32_t atid = inst.aux_type_id;
            res.is_ptr = true;
            res.ptr.kind = PtrKind::LocalAlloca;
            res.ptr.pointee_tid = atid;
            res.ptr.byte_offset = nir_imm_int(&b_, 0);
            // Only use typed scalar/array NIR variable if ALL uses are direct same-type loads/stores
            // (never bitcasted, passed to helper calls, GEP'd to sub-fields, or merged via PHI/Select).
            bool pure_scalar_uses = true;
            bool pure_array_uses = true;
            std::unordered_set<uint32_t> elem_geps;
            const uint32_t arr_elem_tid = (atid < cur_mod_->types.size() && cur_mod_->types[atid].kind == TypeKind::Array)
                                              ? cur_mod_->types[atid].elem_type
                                              : 0;
            for (const auto &bb : fn.blocks) {
                for (const auto &ui : bb.insts) {
                    bool uses_self = false;
                    for (uint32_t op : ui.operands) {
                        if (op == inst.value_id) { uses_self = true; break; }
                    }
                    for (const auto &pi : ui.phi) {
                        if (pi.val_id == inst.value_id) { pure_scalar_uses = false; pure_array_uses = false; }
                    }
                    if (!uses_self) continue;
                    if (ui.kind == InstKind::Load && ui.operands.size() >= 1 && ui.operands[0] == inst.value_id) {
                        if (ui.type_id != atid) pure_scalar_uses = false;
                        pure_array_uses = false;
                    } else if (ui.kind == InstKind::Store && ui.operands.size() >= 2 && ui.operands[0] == inst.value_id) {
                        if (ui.operands[1] == inst.value_id) { pure_scalar_uses = false; pure_array_uses = false; }
                        pure_array_uses = false;
                    } else if (ui.kind == InstKind::Gep && ui.operands.size() == 3 &&
                               ui.operands[0] == inst.value_id && ui.aux_type_id == atid) {
                        pure_scalar_uses = false;
                        elem_geps.insert(ui.value_id);
                    } else {
                        pure_scalar_uses = false;
                        pure_array_uses = false;
                    }
                }
            }
            if (pure_array_uses && !elem_geps.empty()) {
                for (const auto &bb : fn.blocks) {
                    for (const auto &ui : bb.insts) {
                        for (const auto &pi : ui.phi) {
                            if (elem_geps.count(pi.val_id)) pure_array_uses = false;
                        }
                        bool uses_g = false;
                        for (uint32_t op : ui.operands) {
                            if (elem_geps.count(op)) { uses_g = true; break; }
                        }
                        if (!uses_g) continue;
                        if (ui.kind == InstKind::Load && ui.type_id == arr_elem_tid) continue;
                        if (ui.kind == InstKind::Store && ui.operands.size() >= 2 && elem_geps.count(ui.operands[0]) &&
                            !elem_geps.count(ui.operands[1])) continue;
                        pure_array_uses = false;
                    }
                }
            }
            uint32_t alloc_count = 1u;
            if (!inst.operands.empty()) {
                const AirConstant *nc = cur_mod_->lookup_constant(&fn, inst.operands[0]);
                if (nc && nc->kind == ValueKind::ConstInt && nc->int_val > 1u && nc->int_val <= 65536u) {
                    alloc_count = static_cast<uint32_t>(nc->int_val);
                }
            }
            if (alloc_count == 1u && atid < cur_mod_->types.size()) {
                const AirType &at = cur_mod_->types[atid];
                if (pure_array_uses && at.kind == TypeKind::Array && at.count > 0 && at.count <= 256) {
                    uint32_t nc = 1, bs = 32; bool fp = false;
                    if (get_vec_info(at.elem_type, nc, bs, fp)) {
                        const struct glsl_type *et = glsl_type_for(at.elem_type);
                        res.ptr.local_var = create_temp_var(glsl_array_type(et, static_cast<unsigned>(at.count), 0), "alloca_arr");
                        res.ptr.local_is_typed_array = true;
                        res.ptr.local_elem_tid = at.elem_type;
                        const uint32_t esz = cur_mod_->type_size_bytes(at.elem_type);
                        const uint32_t eal = cur_mod_->type_align_bytes(at.elem_type);
                        res.ptr.local_elem_stride = (eal > 1) ? ((esz + eal - 1u) & ~(eal - 1u)) : esz;
                        vals[inst.value_id] = std::move(res);
                        return true;
                    }
                } else if (pure_scalar_uses) {
                    uint32_t nc = 1, bs = 32; bool fp = false;
                    if (get_vec_info(atid, nc, bs, fp)) {
                        res.ptr.local_var = create_temp_var(glsl_type_for(atid), "alloca_val");
                        res.ptr.local_is_scalar_or_vec = true;
                        res.ptr.local_elem_tid = atid;
                        vals[inst.value_id] = std::move(res);
                        return true;
                    }
                }
            }
            const uint32_t esz = std::max(1u, cur_mod_->type_size_bytes(atid));
            const uint32_t eal = cur_mod_->type_align_bytes(atid);
            const uint32_t elem_stride = (eal > 1u) ? ((esz + eal - 1u) & ~(eal - 1u)) : esz;
            const uint32_t total_b = std::max(4u, elem_stride * alloc_count);
            const uint32_t nwords = (total_b + 3u) / 4u;
            res.ptr.local_var = create_temp_var(glsl_array_type(glsl_uint_type(), nwords, 0), "alloca_raw");
            res.ptr.local_elem_stride = 4;
            if (alloc_count <= 64u) {
                std::vector<uint64_t> poffs;
                for (uint32_t ai = 0; ai < alloc_count && poffs.size() < 64u; ++ai) {
                    collect_type_ptr_offsets(atid, static_cast<uint64_t>(ai) * elem_stride, poffs);
                }
                if (!poffs.empty()) {
                    local_alloca_ptr_offsets_[res.ptr.local_var] = std::move(poffs);
                }
            }
            vals[inst.value_id] = std::move(res);
            return true;
        }
        case InstKind::Gep: {
            AirVal base = get_val(fn, vals, inst.operands[0]);
            if (!base.is_ptr) return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "GEP on non-pointer");
            std::vector<uint32_t> idxs(inst.operands.begin() + 1, inst.operands.end());
            if (!compute_gep(fn, vals, base.ptr, inst.aux_type_id, idxs, inst.type_id, res)) return false;
            vals[inst.value_id] = std::move(res);
            return true;
        }
        case InstKind::Load: {
            AirVal pv = get_val(fn, vals, inst.operands[0]);
            if (!pv.is_ptr) return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "Load from non-pointer");
            if (!lower_load(pv.ptr, inst.type_id, inst.alignment, res)) return false;
            vals[inst.value_id] = std::move(res);
            return true;
        }
        case InstKind::Store: {
            AirVal pv = get_val(fn, vals, inst.operands[0]);
            AirVal vv = get_val(fn, vals, inst.operands[1]);
            if (!pv.is_ptr) return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "Store to non-pointer");
            return lower_store(pv.ptr, vv, inst.alignment);
        }
        case InstKind::Fence: {
            struct _nir_barrier_indices idx{};
            idx.execution_scope = SCOPE_NONE;
            idx.memory_scope = SCOPE_DEVICE;
            idx.memory_semantics = static_cast<nir_memory_semantics>(NIR_MEMORY_ACQ_REL);
            idx.memory_modes = static_cast<nir_variable_mode>(nir_var_mem_ssbo | nir_var_mem_shared);
            _nir_build_barrier(&b_, idx);
            return true;
        }
        case InstKind::AtomicRmw: {
            AirVal pv = get_val(fn, vals, inst.operands[0]);
            AirVal vv = get_val(fn, vals, inst.operands[1]);
            if (!pv.is_ptr || !vv.ssa) return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "AtomicRmw invalid operands");
            if (inst.opcode == 4) {
                // LLVM AtomicRmw opcode 4 is NAND (not supported natively by A740 NIR atomics) -> Contract 7 reject!
                return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "unsupported AtomicRmw NAND opcode (4)");
            }
            static constexpr nir_atomic_op kMap[15] = {
                nir_atomic_op_xchg, nir_atomic_op_iadd, nir_atomic_op_iadd, nir_atomic_op_iand,
                nir_atomic_op_iand, nir_atomic_op_ior,  nir_atomic_op_ixor, nir_atomic_op_imax,
                nir_atomic_op_imin, nir_atomic_op_umax, nir_atomic_op_umin, nir_atomic_op_fadd,
                nir_atomic_op_fadd, nir_atomic_op_fmax, nir_atomic_op_fmin,
            };
            if (inst.opcode >= 15) return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "unsupported AtomicRmw op");
            nir_def *val = vv.ssa;
            if (inst.opcode == 2) val = nir_ineg(&b_, val);
            else if (inst.opcode == 12) val = nir_fneg(&b_, val);
            nir_def *old = nullptr;
            if (!lower_atomic_rmw(pv.ptr, kMap[inst.opcode], val, false, old)) return false;
            res.ssa = old;
            vals[inst.value_id] = std::move(res);
            return true;
        }
        case InstKind::CmpXchg: {
            AirVal pv = get_val(fn, vals, inst.operands[0]);
            AirVal cv = get_val(fn, vals, inst.operands[1]);
            AirVal nv = get_val(fn, vals, inst.operands[2]);
            if (!pv.is_ptr || !cv.ssa || !nv.ssa) return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "CmpXchg invalid operands");
            nir_def *old = nullptr;
            if (!lower_atomic_cmpxchg(pv.ptr, cv.ssa, nv.ssa, false, old)) return false;
            res.is_agg = true;
            AirVal f0; f0.type_id = cv.type_id; f0.ssa = old;
            AirVal f1; f1.type_id = cur_mod_->types[inst.type_id].fields[1]; f1.ssa = nir_ieq(&b_, old, cv.ssa);
            res.agg = {f0, f1};
            vals[inst.value_id] = std::move(res);
            return true;
        }
        case InstKind::Call: {
            if (const AirConstant *callee_c = cur_mod_->lookup_constant(&fn, inst.callee_val_id);
                callee_c && callee_c->kind == ValueKind::ConstInlineAsm) {
                // Chromium / ANGLE Metal injects empty side-effect inline asm (`__asm__("")`)
                // inside GLSL->MSL loops to preserve forward progress. Lower an exact empty
                // void/0-arg inline asm barrier as a no-op; reject any non-empty template,
                // constraints, arguments, or return value honestly under Contract 7.
                bool fn_ret_is_void = true;
                if (inst.aux_type_id < cur_mod_->types.size() &&
                    cur_mod_->types[inst.aux_type_id].kind == TypeKind::Function) {
                    const uint32_t rtid = cur_mod_->types[inst.aux_type_id].elem_type;
                    fn_ret_is_void = (rtid < cur_mod_->types.size() &&
                                      cur_mod_->types[rtid].kind == TypeKind::Void);
                }
                if (callee_c->inline_asm.empty() && callee_c->inline_asm_constraints.empty() &&
                    inst.value_id == 0 && inst.operands.empty() && fn_ret_is_void) {
                    return true;
                }
                return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE,
                            "unsupported inline assembly call (asm=\"" + callee_c->inline_asm +
                                "\", constraints=\"" + callee_c->inline_asm_constraints + "\")");
            }

            std::vector<AirVal> cargs;
            cargs.reserve(inst.operands.size());
            for (uint32_t op_id : inst.operands) cargs.push_back(get_val(fn, vals, op_id));

            const AirModule *callee_mod = cur_mod_;
            const AirFunction *callee = cur_mod_->lookup_function(inst.callee_val_id);
            if (!callee) {
                AirVal fpv = get_val(fn, vals, inst.callee_val_id);
                if (fpv.is_ptr && fpv.ptr.kind == PtrKind::FunctionRef && fpv.ptr.fn_ref) {
                    callee_mod = fpv.ptr.fn_ref_mod ? fpv.ptr.fn_ref_mod : cur_mod_;
                    callee = fpv.ptr.fn_ref;
                }
            }
            if (callee) {
                if (!callee->is_declaration) {
                    AirVal sub_ret;
                    if (!inline_call_target(*callee_mod, *callee, cargs, inst.type_id, sub_ret, nullptr)) return false;
                    if (inst.value_id != 0) vals[inst.value_id] = std::move(sub_ret);
                    return true;
                }
                if (starts_with(callee->name, "air.") || starts_with(callee->name, "llvm.")) {
                    if (!lower_intrinsic_call(callee->name, inst, cargs, res)) return false;
                    if (inst.value_id != 0) vals[inst.value_id] = std::move(res);
                    return true;
                }
                // Direct external / MTLLinkedFunctions / MTLFunctionStitchingGraph call
                const std::string lookup_name = callee->name;
                const std::string stripped = strip_vis_suffix(lookup_name);
                const std::string mangled_base = extract_itanium_base_name(stripped);
                auto lit = opts_.linked_functions.find(lookup_name);
                if (lit == opts_.linked_functions.end() && stripped != lookup_name) {
                    lit = opts_.linked_functions.find(stripped);
                }
                if (lit == opts_.linked_functions.end() && !mangled_base.empty()) {
                    lit = opts_.linked_functions.find(mangled_base);
                }
                if (lit != opts_.linked_functions.end()) {
                    if (lit->second.module) {
                        const AirModule *lmod = lit->second.module.get();
                        const AirFunction *lfn = lmod->find_function_by_name(lit->second.entry_name);
                        if (lfn && !lfn->is_declaration) {
                            AirVal sub_ret;
                            if (!inline_call_target(*lmod, *lfn, cargs, inst.type_id, sub_ret,
                                                    &lit->second.func_constants)) {
                                return false;
                            }
                            if (inst.value_id != 0) vals[inst.value_id] = std::move(sub_ret);
                            return true;
                        }
                    } else if (!lit->second.stitched_symbol.empty()) {
                        auto sgit = opts_.stitched_functions.find(lit->second.stitched_symbol);
                        if (sgit != opts_.stitched_functions.end()) {
                            AirVal sub_ret;
                            if (!inline_stitch_graph(sgit->second, cargs, cur_mod_, inst.type_id, sub_ret, nullptr, nullptr)) {
                                return false;
                            }
                            if (inst.value_id != 0) vals[inst.value_id] = std::move(sub_ret);
                            return true;
                        }
                    }
                }
                auto sgit = opts_.stitched_functions.find(stripped);
                if (sgit == opts_.stitched_functions.end() && !mangled_base.empty()) {
                    sgit = opts_.stitched_functions.find(mangled_base);
                }
                if (sgit != opts_.stitched_functions.end()) {
                    AirVal sub_ret;
                    if (!inline_stitch_graph(sgit->second, cargs, cur_mod_, inst.type_id, sub_ret, nullptr, nullptr)) {
                        return false;
                    }
                    if (inst.value_id != 0) vals[inst.value_id] = std::move(sub_ret);
                    return true;
                }
                if (stripped != lookup_name) {
                    // Also allow same-module [[visible]] definition matching stripped or Itanium base name
                    const AirFunction *same = callee_mod->find_function_by_name(stripped);
                    if (!same || same->is_declaration) {
                        const std::string &want = mangled_base.empty() ? stripped : mangled_base;
                        for (const auto &cf : callee_mod->functions) {
                            if (cf.is_declaration) continue;
                            if (extract_itanium_base_name(cf.name) == want) {
                                same = &cf;
                                break;
                            }
                        }
                    }
                    if (same && !same->is_declaration) {
                        AirVal sub_ret;
                        if (!inline_call_target(*callee_mod, *same, cargs, inst.type_id, sub_ret, nullptr)) return false;
                        if (inst.value_id != 0) vals[inst.value_id] = std::move(sub_ret);
                        return true;
                    }
                }
                // External non-intrinsic function declaration -> Contract 7 missing linked function!
                std::vector<std::string> linked_names;
                linked_names.reserve(opts_.linked_functions.size());
                for (const auto &[k, _] : opts_.linked_functions) {
                    linked_names.push_back(strip_vis_suffix(k));
                }
                std::sort(linked_names.begin(), linked_names.end());
                linked_names.erase(std::unique(linked_names.begin(), linked_names.end()), linked_names.end());
                std::string linked_list;
                const size_t show_n = std::min<size_t>(linked_names.size(), 8u);
                for (size_t li = 0; li < show_n; ++li) {
                    if (li) linked_list += ",";
                    linked_list += linked_names[li];
                }
                if (linked_names.size() > show_n) linked_list += ",...";
                return fail(A830_AIR_ERR_MISSING_LINKED_FUNCTION,
                            "unresolved external/linked function: " + callee->name +
                                " (linked_n=" + std::to_string(linked_names.size()) +
                                ", linked=[" + linked_list + "]" +
                                ", stitched_n=" + std::to_string(opts_.stitched_functions.size()) +
                                ", mtlb_n=" + std::to_string(opts_.mtlb_function_count) +
                                ", fc_n=" + std::to_string(cur_func_constants_ ? cur_func_constants_->size() : 0u) +
                                ", is_dag=" + std::to_string(cur_fn_is_dag_ ? 1u : 0u) +
                                ", live_bbs=" + std::to_string(cur_fn_live_bbs_) + "/" +
                                std::to_string(cur_fn_total_bbs_) + ")");
            }

            // Indirect function pointer call (MTLVisibleFunctionTable dispatch!)
            AirVal fpv = get_val(fn, vals, inst.callee_val_id);
            if (fpv.is_ptr && fpv.ptr.kind == PtrKind::PredicatedOff) {
                if (inst.value_id != 0) vals[inst.value_id] = make_zero_val(inst.type_id);
                return true;
            }
            if (!fpv.is_ptr || fpv.ptr.kind != PtrKind::VisibleFuncPtr) {
                return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "indirect/unknown function call");
            }
            auto vit = opts_.visible_function_tables.find(fpv.ptr.vft_location);
            if (vit == opts_.visible_function_tables.end() || vit->second.empty()) {
                return fail(A830_AIR_ERR_MISSING_LINKED_FUNCTION,
                            "unbound visible_function_table at location_index=" +
                                std::to_string(fpv.ptr.vft_location));
            }
            const auto &table = vit->second;
            struct VftResolved {
                const AirModule *mod = nullptr;
                const AirFunction *fn = nullptr;
                const std::unordered_map<uint32_t, FuncConstBinding> *fcs = nullptr;
                const StitchGraphDef *stitch = nullptr;
                bool is_empty = false;
            };
            std::vector<VftResolved> targets;
            targets.reserve(table.size());
            for (size_t ti = 0; ti < table.size(); ++ti) {
                if (table[ti].is_empty_slot) {
                    targets.push_back(VftResolved{nullptr, nullptr, nullptr, nullptr, true});
                    continue;
                }
                if (!table[ti].stitched_symbol.empty()) {
                    auto sgit = opts_.stitched_functions.find(table[ti].stitched_symbol);
                    if (sgit == opts_.stitched_functions.end()) {
                        return fail(A830_AIR_ERR_MISSING_LINKED_FUNCTION,
                                    "visible_function_table[" + std::to_string(fpv.ptr.vft_location) + "][" +
                                        std::to_string(ti) + "] missing stitched graph: " + table[ti].stitched_symbol);
                    }
                    targets.push_back(VftResolved{nullptr, nullptr, nullptr, &sgit->second, false});
                    continue;
                }
                const AirModule *tm = table[ti].module.get();
                const AirFunction *tf = tm ? tm->find_function_by_name(table[ti].entry_name) : nullptr;
                if (!tm || !tf || tf->is_declaration) {
                    return fail(A830_AIR_ERR_MISSING_LINKED_FUNCTION,
                                "visible_function_table[" + std::to_string(fpv.ptr.vft_location) + "][" +
                                    std::to_string(ti) + "] missing definition: " + table[ti].entry_name);
                }
                targets.push_back(VftResolved{tm, tf, &table[ti].func_constants, nullptr, false});
            }
            auto invoke_vft_target = [&](const VftResolved &t, AirVal &ret_out) -> bool {
                if (t.is_empty) {
                    ret_out = make_zero_val(inst.type_id);
                    return true;
                }
                if (t.stitch) {
                    return inline_stitch_graph(*t.stitch, cargs, cur_mod_, inst.type_id, ret_out, nullptr, nullptr);
                }
                return inline_call_target(*t.mod, *t.fn, cargs, inst.type_id, ret_out, t.fcs);
            };
            nir_def *idx_def = fpv.ptr.vft_index ? fpv.ptr.vft_index : nir_imm_int(&b_, 0);
            uint64_t const_idx = 0;
            if (targets.size() == 1 || (eval_const_u64(idx_def, const_idx) && const_idx < targets.size())) {
                const size_t pick = (targets.size() == 1) ? 0u : static_cast<size_t>(const_idx);
                AirVal sub_ret;
                if (!invoke_vft_target(targets[pick], sub_ret)) {
                    return false;
                }
                if (inst.value_id != 0) vals[inst.value_id] = std::move(sub_ret);
                return true;
            }
            // Dynamic runtime VFT dispatch via if (idx == k) chain + recursive result SpillSlot
            SpillSlot ret_slot;
            const bool has_ret = (inst.value_id != 0) && create_spill_slot(inst.type_id, "vft_ret", ret_slot);
            std::function<void(SpillSlot &, const AirVal &)> store_vft = [&](SpillSlot &ss, const AirVal &v) {
                if (ss.is_agg && v.is_agg) {
                    for (size_t fi = 0; fi < ss.agg_children.size() && fi < v.agg.size(); ++fi) {
                        store_vft(ss.agg_children[fi], v.agg[fi]);
                    }
                } else if (ss.is_ptr_offset && v.is_ptr) {
                    if (!ss.has_ptr_tmpl && v.ptr.kind != PtrKind::Invalid) {
                        ss.ptr_tmpl = v.ptr;
                        ss.ptr_tmpl.byte_offset = nullptr;
                        ss.ptr_tmpl.null_tex_cond = nullptr;
                        ss.has_ptr_tmpl = true;
                    }
                    nir_store_var(&b_, ss.var, v.ptr.byte_offset ? v.ptr.byte_offset : nir_imm_int(&b_, 0), 1);
                    if (ss.null_tex_var) {
                        nir_def *nf = v.ptr.null_tex_cond
                                          ? v.ptr.null_tex_cond
                                          : nir_imm_bool(&b_, v.ptr.is_null_tex || v.ptr.kind == PtrKind::Invalid);
                        if (v.ptr.null_tex_cond || v.ptr.is_null_tex || v.ptr.kind == PtrKind::Invalid) {
                            ss.has_null_state = true;
                        }
                        nir_store_var(&b_, ss.null_tex_var, nf, 1);
                    }
                } else if (ss.var && v.ssa) {
                    nir_store_var(&b_, ss.var, v.ssa, (1u << v.ssa->num_components) - 1u);
                }
            };
            std::function<AirVal(const SpillSlot &)> load_vft = [&](const SpillSlot &ss) -> AirVal {
                AirVal out_v;
                out_v.type_id = ss.type_id;
                if (ss.is_agg) {
                    out_v.is_agg = true;
                    out_v.agg.reserve(ss.agg_children.size());
                    for (const auto &ch : ss.agg_children) out_v.agg.push_back(load_vft(ch));
                } else if (ss.is_ptr_offset && ss.has_ptr_tmpl) {
                    out_v.is_ptr = true;
                    out_v.ptr = ss.ptr_tmpl;
                    out_v.ptr.byte_offset = nir_load_var(&b_, ss.var);
                    if (ss.null_tex_var && ss.has_null_state) {
                        out_v.ptr.null_tex_cond = nir_load_var(&b_, ss.null_tex_var);
                    }
                } else if (ss.var) {
                    out_v.ssa = nir_load_var(&b_, ss.var);
                }
                return out_v;
            };
            std::vector<nir_if *> ifs;
            for (size_t k = 0; k < targets.size(); ++k) {
                const bool is_last = (k + 1 == targets.size());
                if (!is_last) {
                    nir_if *nif = nir_push_if(&b_, nir_ieq_imm(&b_, idx_def, static_cast<int64_t>(k)));
                    ifs.push_back(nif);
                }
                AirVal branch_ret;
                if (!invoke_vft_target(targets[k], branch_ret)) {
                    return false;
                }
                if (has_ret) store_vft(ret_slot, branch_ret);
                if (!is_last) {
                    nir_push_else(&b_, ifs.back());
                }
            }
            for (auto it = ifs.rbegin(); it != ifs.rend(); ++it) {
                nir_pop_if(&b_, *it);
            }
            if (has_ret) {
                vals[inst.value_id] = load_vft(ret_slot);
            }
            return true;
        }
        default:
            return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "unsupported LLVM instruction kind");
    }
}


void AirToNirLowerer::remap_val_types(AirVal &v, const AirModule &dst_mod, uint32_t dst_tid) {
    if (dst_tid >= dst_mod.types.size()) {
        v.type_id = dst_tid;
        return;
    }
    const AirType &t = dst_mod.types[dst_tid];
    // Unwrap single-field wrapper struct (e.g. %struct.metal::texture2d{ opaque* } -> opaque*)
    if (v.is_agg && v.agg.size() == 1u && t.kind != TypeKind::Struct && t.kind != TypeKind::Array) {
        AirVal inner = std::move(v.agg[0]);
        v = std::move(inner);
    }
    // Wrap scalar/ptr into single-field wrapper struct (e.g. opaque* -> %struct.metal::texture2d{ opaque* })
    if (!v.is_agg && t.kind == TypeKind::Struct && t.fields.size() == 1u) {
        AirVal inner = std::move(v);
        remap_val_types(inner, dst_mod, t.fields[0]);
        v = AirVal{};
        v.is_agg = true;
        v.type_id = dst_tid;
        v.agg.push_back(std::move(inner));
        return;
    }
    v.type_id = dst_tid;
    if (v.is_ptr && t.kind == TypeKind::Pointer) {
        v.ptr.pointee_tid = t.elem_type;
    } else if (v.is_agg && t.kind == TypeKind::Struct) {
        for (size_t fi = 0; fi < v.agg.size() && fi < t.fields.size(); ++fi) {
            remap_val_types(v.agg[fi], dst_mod, t.fields[fi]);
        }
    } else if (v.is_agg && t.kind == TypeKind::Array) {
        for (auto &el : v.agg) {
            remap_val_types(el, dst_mod, t.elem_type);
        }
    }
}


bool AirToNirLowerer::inline_call_target(const AirModule &target_mod,
                        const AirFunction &target_fn,
                        const std::vector<AirVal> &cargs,
                        uint32_t caller_ret_tid,
                        AirVal &out_ret,
                        const std::unordered_map<uint32_t, FuncConstBinding> *callee_fcs) {
    if (inline_depth_ >= 16) {
        return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "max helper inline depth exceeded: " + target_fn.name);
    }
    const AirModule *saved_mod = cur_mod_;
    const AirFunction *saved_fn = cur_fn_;
    const auto *saved_fcs = cur_func_constants_;
    cur_mod_ = &target_mod;
    if (callee_fcs) {
        cur_func_constants_ = callee_fcs;
    }

    // Enforce required function constants on cross-module linked targets (Contract 7)
    if (callee_fcs) {
        for (const auto &fc : target_mod.func_constants) {
            if (fc.required && cur_func_constants_->find(fc.index) == cur_func_constants_->end()) {
                cur_mod_ = saved_mod;
                cur_fn_ = saved_fn;
                cur_func_constants_ = saved_fcs;
                return fail(A830_AIR_ERR_MISSING_REQUIRED_FC,
                            "required Metal function constant missing in linked function '" + target_fn.name +
                                "': index=" + std::to_string(fc.index) + " (" + fc.user_name + ")");
            }
        }
    }

    // Run any unexecuted air.static_init constructors in cross-module linked targets once.
    if (initialized_mods_.insert(&target_mod).second) {
        const bool saved_init = in_static_init_;
        in_static_init_ = true;
        for (const auto &sfn : target_mod.functions) {
            const bool is_ctor = (sfn.section == "air.static_init") || starts_with(sfn.name, "_GLOBAL__sub_I_");
            if (!sfn.is_declaration && is_ctor && sfn.arg_value_ids.empty()) {
                std::unordered_map<uint32_t, AirVal> init_vals;
                AirVal init_ret;
                if (!lower_function(sfn, init_vals, false, init_ret)) {
                    in_static_init_ = saved_init;
                    cur_mod_ = saved_mod;
                    cur_fn_ = saved_fn;
                    cur_func_constants_ = saved_fcs;
                    return false;
                }
            }
        }
        in_static_init_ = saved_init;
    }

    // If a stitch graph passed an aggregate struct where the callee ABI flattened struct fields,
    // unpack matching aggregates left-to-right ONLY when cargs.size() < target_fn.arg_value_ids.size().
    std::vector<AirVal> bound_args = cargs;
    if (bound_args.size() < target_fn.arg_value_ids.size()) {
        std::vector<AirVal> expanded;
        expanded.reserve(target_fn.arg_value_ids.size());
        size_t ti = 0;
        for (size_t ci = 0; ci < bound_args.size(); ++ci) {
            const AirVal &a = bound_args[ci];
            const size_t rem_c = bound_args.size() - ci;
            const size_t rem_t = (ti < target_fn.arg_value_ids.size()) ? (target_fn.arg_value_ids.size() - ti) : 0u;
            bool should_unpack = false;
            if (a.is_agg && a.agg.size() > 1u && rem_c < rem_t && ti < target_fn.arg_type_ids.size()) {
                const uint32_t ttid = target_fn.arg_type_ids[ti];
                const bool target_same_struct =
                    (ttid < target_mod.types.size() && target_mod.types[ttid].kind == TypeKind::Struct &&
                     target_mod.types[ttid].fields.size() == a.agg.size());
                if (!target_same_struct) should_unpack = true;
            }
            if (should_unpack) {
                for (const auto &ch : a.agg) {
                    expanded.push_back(ch);
                    ++ti;
                }
            } else {
                expanded.push_back(a);
                ++ti;
            }
        }
        if (expanded.size() == target_fn.arg_value_ids.size()) {
            bound_args = std::move(expanded);
        }
    }

    std::unordered_map<uint32_t, AirVal> sub_vals;
    for (size_t i = 0; i < target_fn.arg_value_ids.size() && i < bound_args.size(); ++i) {
        AirVal av = bound_args[i];
        if (i < target_fn.arg_type_ids.size()) {
            const uint32_t ptid = target_fn.arg_type_ids[i];
            if (av.is_ptr && !av.ssa &&
                av.ptr.kind != PtrKind::Texture && av.ptr.kind != PtrKind::Sampler &&
                av.ptr.kind != PtrKind::Imageblock && ptid < target_mod.types.size()) {
                uint32_t chk = ptid;
                if (target_mod.types[chk].kind == TypeKind::Struct &&
                    target_mod.types[chk].fields.size() == 1u) {
                    chk = target_mod.types[chk].fields[0];
                }
                if (chk < target_mod.types.size() && target_mod.types[chk].kind != TypeKind::Pointer) {
                    AirVal loaded;
                    if (!lower_load(av.ptr, ptid, 1u, loaded)) {
                        cur_mod_ = saved_mod;
                        cur_fn_ = saved_fn;
                        cur_func_constants_ = saved_fcs;
                        return false;
                    }
                    av = std::move(loaded);
                }
            }
            remap_val_types(av, target_mod, ptid);
        }
        sub_vals[target_fn.arg_value_ids[i]] = std::move(av);
    }
    ++inline_depth_;
    AirVal sub_ret;
    const bool ok = lower_function(target_fn, sub_vals, false, sub_ret);
    --inline_depth_;
    cur_mod_ = saved_mod;
    cur_fn_ = saved_fn;
    cur_func_constants_ = saved_fcs;
    if (!ok) return false;
    if (saved_mod && caller_ret_tid < saved_mod->types.size()) {
        remap_val_types(sub_ret, *saved_mod, caller_ret_tid);
    }
    out_ret = std::move(sub_ret);
    return true;
}


bool AirToNirLowerer::resolve_stitch_callee(const StitchGraphDef &graph,
                           const std::string &raw_name,
                           const AirModule *&out_mod,
                           const AirFunction *&out_fn,
                           const std::unordered_map<uint32_t, FuncConstBinding> *&out_fcs,
                           const StitchGraphDef *&out_sub_graph) const {
    out_mod = nullptr;
    out_fn = nullptr;
    out_fcs = nullptr;
    out_sub_graph = nullptr;
    const std::string stripped = strip_vis_suffix(raw_name);
    if (auto it = graph.functions.find(stripped); it != graph.functions.end() && it->second.module) {
        out_mod = it->second.module.get();
        out_fn = out_mod->find_function_by_name(it->second.entry_name);
        out_fcs = &it->second.func_constants;
        return out_fn && !out_fn->is_declaration;
    }
    auto lit = opts_.linked_functions.find(raw_name);
    if (lit == opts_.linked_functions.end() && stripped != raw_name) {
        lit = opts_.linked_functions.find(stripped);
    }
    if (lit != opts_.linked_functions.end()) {
        if (lit->second.module) {
            out_mod = lit->second.module.get();
            out_fn = out_mod->find_function_by_name(lit->second.entry_name);
            out_fcs = &lit->second.func_constants;
            return out_fn && !out_fn->is_declaration;
        }
        if (!lit->second.stitched_symbol.empty()) {
            auto git = opts_.stitched_functions.find(lit->second.stitched_symbol);
            if (git != opts_.stitched_functions.end()) {
                out_sub_graph = &git->second;
                return true;
            }
        }
    }
    if (auto git = opts_.stitched_functions.find(stripped); git != opts_.stitched_functions.end()) {
        out_sub_graph = &git->second;
        return true;
    }
    if (cur_mod_) {
        if (const AirFunction *same = cur_mod_->find_function_by_name(stripped); same && !same->is_declaration) {
            out_mod = cur_mod_;
            out_fn = same;
            out_fcs = cur_func_constants_;
            return true;
        }
    }
    return false;
}


bool AirToNirLowerer::inline_stitch_graph(const StitchGraphDef &graph,
                         const std::vector<AirVal> &inputs,
                         const AirModule *caller_mod,
                         uint32_t caller_ret_tid,
                         AirVal &out_ret,
                         const AirModule **out_ret_mod,
                         uint32_t *out_ret_tid) {
    if (inline_depth_ >= 16) {
        return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE,
                    "max stitch graph inline depth exceeded: " + graph.symbol_name);
    }
    if (graph.nodes.empty() || graph.output_node_index >= graph.nodes.size()) {
        return fail(A830_AIR_ERR_INVALID_ARGUMENT,
                    "invalid stitch graph output_node_index: " + graph.symbol_name);
    }
    const size_t nnodes = graph.nodes.size();
    std::vector<uint8_t> state(nnodes, 0u); // 0=unvisited, 1=visiting, 2=done
    std::vector<AirVal> results(nnodes);
    std::vector<const AirModule *> res_mods(nnodes, nullptr);
    std::vector<uint32_t> res_tids(nnodes, 0u);

    std::function<bool(uint32_t)> eval_node = [&](uint32_t ni) -> bool {
        if (ni >= nnodes) {
            return fail(A830_AIR_ERR_INVALID_ARGUMENT, "stitch node index out of bounds");
        }
        if (state[ni] == 2u) return true;
        if (state[ni] == 1u) {
            return fail(A830_AIR_ERR_INVALID_ARGUMENT,
                        "cycle detected in MTLFunctionStitchingGraph: " + graph.symbol_name);
        }
        state[ni] = 1u;
        const StitchNodeDef &node = graph.nodes[ni];
        for (uint32_t dep : node.control_deps) {
            if (!eval_node(dep)) return false;
        }
        std::vector<AirVal> nargs;
        nargs.reserve(node.args.size());
        for (const StitchArgDef &sa : node.args) {
            if (sa.is_input) {
                if (sa.index >= inputs.size()) {
                    return fail(A830_AIR_ERR_INVALID_ARGUMENT,
                                "stitch input index " + std::to_string(sa.index) +
                                    " out of range in graph: " + graph.symbol_name);
                }
                nargs.push_back(inputs[sa.index]);
            } else {
                if (!eval_node(sa.index)) return false;
                nargs.push_back(results[sa.index]);
            }
        }
        const AirModule *cmod = nullptr;
        const AirFunction *cfn = nullptr;
        const std::unordered_map<uint32_t, FuncConstBinding> *cfcs = nullptr;
        const StitchGraphDef *csub = nullptr;
        if (!resolve_stitch_callee(graph, node.callee_name, cmod, cfn, cfcs, csub)) {
            return fail(A830_AIR_ERR_MISSING_LINKED_FUNCTION,
                        "unresolved stitchable function '" + node.callee_name +
                            "' in stitched graph: " + graph.symbol_name);
        }
        AirVal rval;
        if (csub) {
            const AirModule *rm = nullptr;
            uint32_t rt = 0;
            ++inline_depth_;
            const bool ok = inline_stitch_graph(*csub, nargs, nullptr, 0u, rval, &rm, &rt);
            --inline_depth_;
            if (!ok) return false;
            res_mods[ni] = rm;
            res_tids[ni] = rt;
        } else {
            const uint32_t fn_ret_tid =
                (cfn->func_type_id < cmod->types.size()) ? cmod->types[cfn->func_type_id].elem_type : 0u;
            // Keep return types in cmod's type space until the caller remaps them!
            const AirModule *saved_m = cur_mod_;
            cur_mod_ = cmod;
            const bool ok = inline_call_target(*cmod, *cfn, nargs, fn_ret_tid, rval, cfcs);
            cur_mod_ = saved_m;
            if (!ok) return false;
            res_mods[ni] = cmod;
            res_tids[ni] = fn_ret_tid;
        }
        results[ni] = std::move(rval);
        state[ni] = 2u;
        return true;
    };

    if (!eval_node(graph.output_node_index)) return false;
    AirVal final_ret = std::move(results[graph.output_node_index]);
    if (caller_mod && caller_ret_tid < caller_mod->types.size()) {
        remap_val_types(final_ret, *caller_mod, caller_ret_tid);
    }
    if (out_ret_mod) *out_ret_mod = res_mods[graph.output_node_index];
    if (out_ret_tid) *out_ret_tid = res_tids[graph.output_node_index];
    out_ret = std::move(final_ret);
    return true;
}


NirBuildOutput AirToNirLowerer::run_standalone_stitch() {
    NirBuildOutput out;
    auto git = opts_.stitched_functions.find(opts_.standalone_stitch_symbol);
    if (git == opts_.stitched_functions.end()) {
        out.status = A830_AIR_ERR_FUNCTION_NOT_FOUND;
        out.error_detail = "standalone stitched function not found: " + opts_.standalone_stitch_symbol;
        return out;
    }
    const StitchGraphDef &root_graph = git->second;

    mesa_shader_stage stage = MESA_SHADER_COMPUTE;
    if (entry_.stage == AirStage::Vertex) stage = MESA_SHADER_VERTEX;
    else if (entry_.stage == AirStage::Fragment) stage = MESA_SHADER_FRAGMENT;

    b_ = nir_builder_init_simple_shader(stage, ir3_get_compiler_options(compiler_),
                                        "%s", root_graph.symbol_name.c_str());
    b_.shader->info.internal = false;
    b_.shader->info.use_legacy_math_rules = false;
    b_.shader->info.num_ubos = 0;
    b_.shader->info.num_ssbos = 0;
    b_.shader->info.shared_size = 0;
    if (stage == MESA_SHADER_COMPUTE) {
        const bool has_fixed_ls =
            (opts_.local_size_override[0] || opts_.local_size_override[1] || opts_.local_size_override[2]);
        if (has_fixed_ls) {
            for (int i = 0; i < 3; ++i) {
                const uint32_t ls = opts_.local_size_override[i] ? opts_.local_size_override[i] : 1u;
                b_.shader->info.workgroup_size[i] = static_cast<uint16_t>(ls);
                meta_.local_size[i] = ls;
            }
            b_.shader->info.workgroup_size_variable = false;
        } else {
            for (int i = 0; i < 3; ++i) {
                b_.shader->info.workgroup_size[i] = 0;
                meta_.local_size[i] = 0;
            }
            b_.shader->info.workgroup_size_variable = true;
        }
    }
    meta_.uses_bindless = opts_.bindless;

    // Discover graph inputs by walking reachable nodes (or all nodes for GraphSPI compute kernels).
    const bool is_kernel_spi =
        (root_graph.output_node_index == UINT32_MAX || !root_graph.inputs.empty());
    struct InputSpec {
        bool seen = false;
        const AirModule *mod = nullptr;
        const AirFunction *fn = nullptr;
        uint32_t param_pos = 0;
        uint32_t tid = 0;
        AirArgMeta meta;
    };
    std::map<uint32_t, InputSpec> input_specs;
    uint32_t max_input_idx = root_graph.inputs.empty() ? 0u : static_cast<uint32_t>(root_graph.inputs.size() - 1u);
    bool has_any_input = !root_graph.inputs.empty();
    std::function<bool(const StitchGraphDef &, uint32_t, const std::vector<int32_t> &, int)> scan_graph;
    scan_graph = [&](const StitchGraphDef &g, uint32_t start_ni,
                     const std::vector<int32_t> &input_remap, int depth) -> bool {
        if (depth > 16) return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "max nested stitch scan depth exceeded");
        std::unordered_set<uint32_t> vis_nodes;
        std::function<bool(uint32_t)> walk = [&](uint32_t ni) -> bool {
            if (ni >= g.nodes.size()) return false;
            if (!vis_nodes.insert(ni).second) return true;
            const StitchNodeDef &node = g.nodes[ni];
            for (uint32_t dep : node.control_deps) {
                if (!walk(dep)) return false;
            }
            if (node.is_early_return) {
                for (const StitchArgDef &sa : node.args) {
                    if (!sa.is_input) {
                        if (!walk(sa.index)) return false;
                    }
                }
                return true;
            }
            const AirModule *cmod = nullptr;
            const AirFunction *cfn = nullptr;
            const std::unordered_map<uint32_t, FuncConstBinding> *cfcs = nullptr;
            const StitchGraphDef *csub = nullptr;
            if (!resolve_stitch_callee(g, node.callee_name, cmod, cfn, cfcs, csub)) {
                return fail(A830_AIR_ERR_MISSING_LINKED_FUNCTION,
                            "unresolved stitchable function '" + node.callee_name +
                                "' in standalone stitched graph: " + g.symbol_name);
            }
            std::vector<int32_t> child_remap;
            if (csub) child_remap.resize(node.args.size(), -1);
            for (size_t ai = 0; ai < node.args.size(); ++ai) {
                const StitchArgDef &sa = node.args[ai];
                if (!sa.is_input) {
                    if (!walk(sa.index)) return false;
                    continue;
                }
                int32_t root_in = -1;
                if (depth == 0) {
                    root_in = static_cast<int32_t>(sa.index);
                    has_any_input = true;
                    max_input_idx = std::max(max_input_idx, sa.index);
                } else if (sa.index < input_remap.size()) {
                    root_in = input_remap[sa.index];
                }
                if (csub) {
                    child_remap[ai] = root_in;
                } else if (root_in >= 0 && cmod && cfn && ai < cfn->arg_type_ids.size()) {
                    auto &sp = input_specs[static_cast<uint32_t>(root_in)];
                    if (!sp.seen) {
                        sp.seen = true;
                        sp.mod = cmod;
                        sp.fn = cfn;
                        sp.param_pos = static_cast<uint32_t>(ai);
                        sp.tid = cfn->arg_type_ids[ai];
                        for (const auto &ep : cmod->entries) {
                            if (ep.func_name == cfn->name) {
                                for (const auto &inm : ep.inputs) {
                                    if (inm.arg_index == ai) {
                                        sp.meta = inm;
                                        break;
                                    }
                                }
                                break;
                            }
                        }
                    }
                }
            }
            if (csub) {
                if (!scan_graph(*csub, csub->output_node_index, child_remap, depth + 1)) return false;
            }
            return true;
        };
        if (start_ni == UINT32_MAX) {
            for (uint32_t ni = 0u; ni < g.nodes.size(); ++ni) {
                if (!walk(ni)) return false;
            }
            return true;
        }
        return walk(start_ni);
    };
    if (!scan_graph(root_graph, root_graph.output_node_index, {}, 0)) {
        ralloc_free(b_.shader);
        out.status = status_;
        out.error_detail = err_;
        return out;
    }

    const uint32_t num_inputs = has_any_input ? (max_input_idx + 1u) : 0u;
    std::vector<AirVal> graph_inputs(num_inputs);
    uint32_t next_buf = 0, next_tex = 0, next_samp = 0, next_frag_var = 0, next_vert_attr = 0;
    std::unordered_set<uint32_t> explicit_frag_vars;
    for (uint32_t k = 0; k < num_inputs; ++k) {
        auto it = input_specs.find(k);
        if (it == input_specs.end() || !it->second.seen || !it->second.mod) continue;
        const auto &sp = it->second;
        cur_mod_ = sp.mod;
        AirArgMeta am = sp.meta;
        am.arg_index = k;
        uint32_t bind_tid = sp.tid;

        if (k < root_graph.inputs.size() && root_graph.inputs[k].kind != StitchInputKind::None) {
            const StitchInputDef &spi = root_graph.inputs[k];
            uint32_t check_tid = bind_tid;
            if (check_tid < cur_mod_->types.size() &&
                cur_mod_->types[check_tid].kind == TypeKind::Struct &&
                cur_mod_->types[check_tid].fields.size() == 1u) {
                check_tid = cur_mod_->types[check_tid].fields[0];
            }
            if (spi.kind == StitchInputKind::Texture) {
                am.kind = AirArgKind::Texture;
                am.location_index = spi.binding;
                am.has_location_index = true;
                am.access = 3u;
                if (check_tid < cur_mod_->types.size() && cur_mod_->types[check_tid].kind == TypeKind::Pointer) {
                    const uint32_t et = cur_mod_->types[check_tid].elem_type;
                    const std::string opq =
                        (et < cur_mod_->types.size() && cur_mod_->types[et].kind == TypeKind::Opaque)
                            ? cur_mod_->types[et].name : std::string();
                    am.tex_depth = (opq.find("depth") != std::string::npos);
                    am.tex_array = (opq.find("array") != std::string::npos);
                    if (opq.find("buffer") != std::string::npos) am.tex_dim = 5;
                    else if (opq.find("2d_ms") != std::string::npos) am.tex_dim = 6;
                    else if (opq.find("cube") != std::string::npos) am.tex_dim = 4;
                    else if (opq.find("3d") != std::string::npos) am.tex_dim = 3;
                    else if (opq.find("1d") != std::string::npos) am.tex_dim = 1;
                    else am.tex_dim = 2;
                    if (opq.find("write") != std::string::npos && opq.find("read") == std::string::npos) am.access = 2u;
                    else if (opq.find("read") != std::string::npos && opq.find("write") == std::string::npos) am.access = 1u;
                    bind_tid = check_tid;
                } else if (am.tex_dim == 0) {
                    am.tex_dim = 2;
                }
                if (!bind_single_entry_arg(am, bind_tid, explicit_frag_vars, next_frag_var, next_vert_attr, graph_inputs[k])) {
                    ralloc_free(b_.shader);
                    out.status = status_;
                    out.error_detail = err_;
                    return out;
                }
                continue;
            } else if (spi.kind == StitchInputKind::Sampler) {
                am.kind = AirArgKind::Sampler;
                am.location_index = spi.binding;
                am.has_location_index = true;
                bind_tid = check_tid;
                if (!bind_single_entry_arg(am, bind_tid, explicit_frag_vars, next_frag_var, next_vert_attr, graph_inputs[k])) {
                    ralloc_free(b_.shader);
                    out.status = status_;
                    out.error_detail = err_;
                    return out;
                }
                continue;
            } else if (spi.kind == StitchInputKind::ThreadPosition) {
                am.kind = AirArgKind::ThreadPosInGrid;
                if (!bind_single_entry_arg(am, bind_tid, explicit_frag_vars, next_frag_var, next_vert_attr, graph_inputs[k])) {
                    ralloc_free(b_.shader);
                    out.status = status_;
                    out.error_detail = err_;
                    return out;
                }
                continue;
            } else if (spi.kind == StitchInputKind::BufferAddress) {
                const bool callee_wants_ptr =
                    (check_tid < cur_mod_->types.size() && cur_mod_->types[check_tid].kind == TypeKind::Pointer);
                am.kind = AirArgKind::Buffer;
                am.location_index = spi.binding;
                am.has_location_index = true;
                am.address_space = (callee_wants_ptr && !spi.dereference && cur_mod_->types[check_tid].addr_space)
                                       ? cur_mod_->types[check_tid].addr_space : 2u;
                am.access = (am.address_space == 2u) ? 1u : 3u;
                if (am.address_space == 2u && am.buffer_size == 0u) {
                    am.buffer_size = 65536u;
                }
                AirVal buf_val;
                if (!bind_single_entry_arg(am, callee_wants_ptr ? check_tid : bind_tid,
                                           explicit_frag_vars, next_frag_var, next_vert_attr, buf_val)) {
                    ralloc_free(b_.shader);
                    out.status = status_;
                    out.error_detail = err_;
                    return out;
                }
                if (buf_val.is_ptr && spi.byte_offset != 0u) {
                    buf_val.ptr.byte_offset = buf_val.ptr.byte_offset
                        ? nir_iadd_imm(&b_, buf_val.ptr.byte_offset, static_cast<int>(spi.byte_offset))
                        : nir_imm_int(&b_, static_cast<int>(spi.byte_offset));
                }
                // Keep BufferAddress inputs as a ConstantBuffer PointerRef (with byte_offset applied)
                // so inline_call_target() can dereference per-callee to each callee's exact LLVM
                // parameter type (handles shared BufferAddress inputs passed by pointer to one node
                // and by value of differing types to other nodes). Only eagerly dereference when
                // spi.dereference==true AND the first consumer expects a Pointer (indirected ptr).
                if (spi.dereference && callee_wants_ptr && buf_val.is_ptr) {
                    AirVal loaded;
                    if (!lower_load(buf_val.ptr, check_tid, 1u, loaded)) {
                        ralloc_free(b_.shader);
                        out.status = status_;
                        out.error_detail = err_;
                        return out;
                    }
                    graph_inputs[k] = std::move(loaded);
                } else {
                    graph_inputs[k] = std::move(buf_val);
                }
                continue;
            }
        }

        if (am.kind == AirArgKind::Unknown && bind_tid < cur_mod_->types.size()) {
            uint32_t check_tid = bind_tid;
            if (cur_mod_->types[check_tid].kind == TypeKind::Struct &&
                cur_mod_->types[check_tid].fields.size() == 1u) {
                check_tid = cur_mod_->types[check_tid].fields[0];
            }
            const AirType &t = cur_mod_->types[check_tid];
            if (t.kind == TypeKind::Pointer) {
                const std::string opq =
                    (t.elem_type < cur_mod_->types.size() && cur_mod_->types[t.elem_type].kind == TypeKind::Opaque)
                        ? cur_mod_->types[t.elem_type].name
                        : std::string();
                if (opq.find("texture") != std::string::npos || opq.find("depth") != std::string::npos) {
                    am.kind = AirArgKind::Texture;
                    am.location_index = next_tex++;
                    am.has_location_index = true;
                    am.access = 1u;
                    am.tex_depth = (opq.find("depth") != std::string::npos);
                    am.tex_array = (opq.find("array") != std::string::npos);
                    if (opq.find("buffer") != std::string::npos) am.tex_dim = 5;
                    else if (opq.find("2d_ms") != std::string::npos) am.tex_dim = 6;
                    else if (opq.find("cube") != std::string::npos) am.tex_dim = 4;
                    else if (opq.find("3d") != std::string::npos) am.tex_dim = 3;
                    else if (opq.find("1d") != std::string::npos) am.tex_dim = 1;
                    else am.tex_dim = 2;
                    bind_tid = check_tid;
                } else if (opq.find("sampler") != std::string::npos) {
                    am.kind = AirArgKind::Sampler;
                    am.location_index = next_samp++;
                    am.has_location_index = true;
                    bind_tid = check_tid;
                } else {
                    am.kind = AirArgKind::Buffer;
                    am.location_index = next_buf++;
                    am.has_location_index = true;
                    am.address_space = t.addr_space ? t.addr_space : 1u;
                    am.access = (am.address_space == 2u) ? 1u : 3u;
                    bind_tid = check_tid;
                }
            } else if (entry_.stage == AirStage::Vertex) {
                am.kind = AirArgKind::VertexInput;
                am.location_index = next_vert_attr++;
                am.has_location_index = true;
            } else if (entry_.stage == AirStage::Fragment) {
                if (am.arg_name == "position" && t.kind == TypeKind::Vector && t.count == 4) {
                    am.kind = AirArgKind::Position;
                } else {
                    am.kind = AirArgKind::FragmentInput;
                    am.location_index = next_frag_var;
                    am.has_location_index = true;
                    explicit_frag_vars.insert(next_frag_var++);
                }
            } else {
                am.kind = AirArgKind::ThreadPosInGrid;
            }
        }
        if (!bind_single_entry_arg(am, bind_tid, explicit_frag_vars, next_frag_var, next_vert_attr, graph_inputs[k])) {
            ralloc_free(b_.shader);
            out.status = status_;
            out.error_detail = err_;
            return out;
        }
    }

    AirVal ret_val;
    const AirModule *ret_mod = nullptr;
    uint32_t ret_tid = 0;
    if (is_kernel_spi) {
        // Execute void GraphSPI compute kernel nodes in topological order with structured EarlyReturnNode support.
        const size_t nnodes = root_graph.nodes.size();
        std::vector<uint8_t> nstate(nnodes, 0u);
        std::vector<AirVal> nresults(nnodes);
        std::vector<nir_if *> early_ifs;

        std::function<bool(uint32_t)> exec_spi_node = [&](uint32_t ni) -> bool {
            if (ni >= nnodes) {
                return fail(A830_AIR_ERR_INVALID_ARGUMENT, "GraphSPI node index out of bounds");
            }
            if (nstate[ni] == 2u) return true;
            if (nstate[ni] == 1u) {
                return fail(A830_AIR_ERR_INVALID_ARGUMENT,
                            "cycle detected in GraphSPI: " + root_graph.symbol_name);
            }
            nstate[ni] = 1u;
            const StitchNodeDef &node = root_graph.nodes[ni];
            for (uint32_t dep : node.control_deps) {
                if (!exec_spi_node(dep)) return false;
            }
            std::vector<AirVal> nargs;
            nargs.reserve(node.args.size());
            for (const StitchArgDef &sa : node.args) {
                if (sa.is_input) {
                    if (sa.index >= graph_inputs.size()) {
                        return fail(A830_AIR_ERR_INVALID_ARGUMENT,
                                    "GraphSPI input index out of range: " + root_graph.symbol_name);
                    }
                    nargs.push_back(graph_inputs[sa.index]);
                } else {
                    if (!exec_spi_node(sa.index)) return false;
                    nargs.push_back(nresults[sa.index]);
                }
            }
            if (node.is_early_return) {
                if (nargs.empty() || !nargs[0].ssa) {
                    return fail(A830_AIR_ERR_INVALID_ARGUMENT,
                                "GraphSPI EarlyReturnNode missing boolean condition: " + root_graph.symbol_name);
                }
                nir_def *cond = nargs[0].ssa;
                nir_def *cond_b = (cond->bit_size == 1u) ? cond : nir_ine_imm(&b_, cond, 0);
                // Return early when cond == true -> execute subsequent nodes inside `if (!cond)`.
                early_ifs.push_back(nir_push_if(&b_, nir_inot(&b_, cond_b)));
                nstate[ni] = 2u;
                return true;
            }
            const AirModule *cmod = nullptr;
            const AirFunction *cfn = nullptr;
            const std::unordered_map<uint32_t, FuncConstBinding> *cfcs = nullptr;
            const StitchGraphDef *csub = nullptr;
            if (!resolve_stitch_callee(root_graph, node.callee_name, cmod, cfn, cfcs, csub)) {
                return fail(A830_AIR_ERR_MISSING_LINKED_FUNCTION,
                            "unresolved GraphSPI callee '" + node.callee_name +
                                "' in: " + root_graph.symbol_name);
            }
            AirVal rval;
            if (csub) {
                ++inline_depth_;
                const bool ok = inline_stitch_graph(*csub, nargs, nullptr, 0u, rval, nullptr, nullptr);
                --inline_depth_;
                if (!ok) return false;
            } else {
                const uint32_t fn_ret_tid =
                    (cfn->func_type_id < cmod->types.size()) ? cmod->types[cfn->func_type_id].elem_type : 0u;
                const AirModule *saved_m = cur_mod_;
                cur_mod_ = cmod;
                const bool ok = inline_call_target(*cmod, *cfn, nargs, fn_ret_tid, rval, cfcs);
                cur_mod_ = saved_m;
                if (!ok) return false;
            }
            nresults[ni] = std::move(rval);
            nstate[ni] = 2u;
            return true;
        };

        for (uint32_t ni = 0u; ni < nnodes; ++ni) {
            if (!exec_spi_node(ni)) {
                for (auto it = early_ifs.rbegin(); it != early_ifs.rend(); ++it) {
                    nir_pop_if(&b_, *it);
                }
                ralloc_free(b_.shader);
                out.status = status_;
                out.error_detail = err_;
                return out;
            }
        }
        for (auto it = early_ifs.rbegin(); it != early_ifs.rend(); ++it) {
            nir_pop_if(&b_, *it);
        }
    } else if (!inline_stitch_graph(root_graph, graph_inputs, nullptr, 0u, ret_val, &ret_mod, &ret_tid)) {
        ralloc_free(b_.shader);
        out.status = status_;
        out.error_detail = err_;
        return out;
    }

    if (entry_.stage != AirStage::Compute && ret_mod) {
        cur_mod_ = ret_mod;
        std::vector<AirOutputMeta> out_list;
        const std::string out_cname = root_graph.nodes[root_graph.output_node_index].callee_name;
        for (const auto &ep : ret_mod->entries) {
            if (ep.func_name == out_cname && !ep.outputs.empty() &&
                ep.stage != AirStage::Visible) {
                out_list = ep.outputs;
                break;
            }
        }
        if (out_list.empty()) {
            AirOutputMeta om{};
            om.struct_elem_index = 0;
            if (entry_.stage == AirStage::Fragment) {
                om.kind = AirOutputKind::RenderTarget;
                om.rt_index = 0;
            } else if (entry_.stage == AirStage::Vertex) {
                om.kind = AirOutputKind::Position;
            }
            out_list.push_back(om);
        }
        if (!emit_stage_outputs_list(out_list, ret_val)) {
            ralloc_free(b_.shader);
            out.status = status_;
            out.error_detail = err_;
            return out;
        }
    }

    if (status_ != A830_AIR_OK || !finalize_dynamic_threadgroup_layout()) {
        ralloc_free(b_.shader);
        out.status = (status_ != A830_AIR_OK) ? status_ : A830_AIR_ERR_NIR_LOWERING_FAILED;
        out.error_detail = err_;
        return out;
    }
    out.status = A830_AIR_OK;
    out.nir = b_.shader;
    out.meta = std::move(meta_);
    return out;
}

#endif // A830_AIR_HAS_MESA

} // namespace a830::air
