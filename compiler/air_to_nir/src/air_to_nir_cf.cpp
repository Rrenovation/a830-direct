// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "air_to_nir_internal.hpp"

namespace a830::air {

#ifdef A830_AIR_HAS_MESA


bool AirToNirLowerer::lower_function(const AirFunction &fn,
                    std::unordered_map<uint32_t, AirVal> &vals,
                    bool is_entry,
                    AirVal &out_ret) {
    // Inlined callees re-enter lower_function; restore the caller's CFG diagnostics on return.
    struct CfgMetaGuard {
        bool &is_dag_ref;
        uint32_t &live_ref;
        uint32_t &total_ref;
        bool saved_is_dag;
        uint32_t saved_live;
        uint32_t saved_total;
        CfgMetaGuard(bool &d, uint32_t &l, uint32_t &t)
            : is_dag_ref(d), live_ref(l), total_ref(t), saved_is_dag(d), saved_live(l), saved_total(t) {}
        ~CfgMetaGuard() {
            is_dag_ref = saved_is_dag;
            live_ref = saved_live;
            total_ref = saved_total;
        }
    } cfg_meta_guard(cur_fn_is_dag_, cur_fn_live_bbs_, cur_fn_total_bbs_);
    cur_fn_ = &fn;
    cur_fn_is_dag_ = true;
    cur_fn_total_bbs_ = static_cast<uint32_t>(fn.blocks.size());
    cur_fn_live_bbs_ = cur_fn_total_bbs_;
    if (fn.blocks.empty()) return true;

    // Fast path: single basic block (straight-line shader — zero temp vars, zero loops!)
    if (fn.blocks.size() == 1) {
        for (const auto &inst : fn.blocks[0].insts) {
            if (inst.kind == InstKind::Ret) {
                if (!inst.operands.empty()) {
                    AirVal rv = get_val(fn, vals, inst.operands[0]);
                    if (is_entry) { if (!emit_stage_outputs(rv)) return false; }
                    else out_ret = std::move(rv);
                }
                return true;
            }
            if (inst.kind == InstKind::Unreachable) return true;
            if (!lower_non_term_inst(fn, inst, vals)) return false;
        }
        return true;
    }

    // Multi-block CFG:
    // Step 1: Hoist all static Allocas in BB0 so they dominate all blocks.
    std::unordered_set<uint32_t> hoisted_allocas;
    for (const auto &inst : fn.blocks[0].insts) {
        if (inst.kind == InstKind::Alloca) {
            if (!lower_non_term_inst(fn, inst, vals)) return false;
            hoisted_allocas.insert(inst.value_id);
        }
    }

    const size_t nbb = fn.blocks.size();

    // Step 2: Pre-resolve base PointerRef templates, multi-base sets, aggregate pointer fields,
    // LocalAlloca pointer slots & nullability across the entire CFG (fixed-point) so pointer PHIs,
    // cross-BB pointer/struct spills, LocalAlloca dynamic loads, and internal helper calls work
    // across loop back-edges AND never silently drop alternate storage bases or null states!
    PrePtrAnalysis pre_an;
    PreAllocaState pre_alloca;
    for (const auto &[vid, av] : vals) {
        if (av.is_ptr) {
            pre_an.ptr_templates[vid] = av.ptr;
            std::vector<PointerRef> bases;
            if (collect_ptr_active_bases(av.ptr, bases) && !bases.empty()) {
                pre_an.ptr_multi_bases[vid] = std::move(bases);
            }
            if (av.ptr.null_tex_cond || av.ptr.is_null_tex || av.ptr.kind == PtrKind::Invalid) {
                pre_an.ptr_maybe_null.insert(vid);
            }
        } else if (av.is_agg) {
            std::vector<uint32_t> path;
            std::map<std::vector<uint32_t>, PrePtrSummary> fmap;
            seed_pre_agg_from_airval(av, path, fmap);
            if (!fmap.empty()) pre_an.agg_ptr_fields[vid] = std::move(fmap);
        }
    }
    std::unordered_set<const AirFunction *> pre_visiting;
    pre_visiting.insert(&fn);
    if (!run_ptr_prepass(fn, pre_an, pre_alloca, pre_visiting, 0u)) return false;

    // Pre-seed LocalAlloca pointer slots for hoisted allocas from pre-pass summaries so loops and
    // forward/dynamic-offset loads see all storage bases stored anywhere in the CFG before lowering BBs.
    for (uint32_t avid : hoisted_allocas) {
        auto vit = vals.find(avid);
        if (vit == vals.end() || !vit->second.is_ptr || vit->second.ptr.kind != PtrKind::LocalAlloca ||
            !vit->second.ptr.local_var) {
            continue;
        }
        nir_variable *lvar = vit->second.ptr.local_var;
        const uint64_t akey = pre_alloca_key(vit->second.ptr);
        const bool has_dyn = (pre_alloca.has_dyn_store.count(akey) != 0u);
        auto seed_slot = [&](uint64_t bo, const PrePtrSummary &sum) -> bool {
            if (sum.bases.empty() && !sum.maybe_null) return true;
            LocalPtrSlot &lps = local_alloca_ptrs_[lvar][bo];
            if (!lps.base_id_var) {
                lps.base_id_var = create_temp_var(glsl_uint_type(), "lptr_bid");
                lps.offset_var = create_temp_var(glsl_uint_type(), "lptr_off");
                lps.null_var = create_temp_var(glsl_bool_type(), "lptr_null");
            }
            for (const auto &b : sum.bases) {
                if (is_synth_local_alloca(b)) continue;
                if (!collect_ptr_active_bases(b, lps.bases)) {
                    return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE, "local pointer slot exceeded max distinct storage bases");
                }
            }
            if (sum.maybe_null) lps.has_null_state = true;
            return true;
        };
        if (auto sit = pre_alloca.slot_summaries.find(akey); sit != pre_alloca.slot_summaries.end()) {
            for (const auto &[bo, sum] : sit->second) {
                if (!seed_slot(bo, sum)) return false;
            }
        }
        if (has_dyn) {
            if (auto ait = pre_alloca.all_summaries.find(akey); ait != pre_alloca.all_summaries.end()) {
                std::vector<uint64_t> dyn_offs;
                if (auto oit = local_alloca_ptr_offsets_.find(lvar); oit != local_alloca_ptr_offsets_.end()) {
                    dyn_offs = oit->second;
                }
                if (auto sit = pre_alloca.slot_summaries.find(akey); sit != pre_alloca.slot_summaries.end()) {
                    for (const auto &[bo, _] : sit->second) {
                        if (std::find(dyn_offs.begin(), dyn_offs.end(), bo) == dyn_offs.end()) {
                            dyn_offs.push_back(bo);
                        }
                    }
                }
                if (dyn_offs.empty() && glsl_type_is_array(lvar->type)) {
                    const uint32_t total_bytes = glsl_get_length(lvar->type) * 4u;
                    if (total_bytes >= 8u && total_bytes / 8u <= 64u) {
                        for (uint32_t so = 0; so + 8u <= total_bytes; so += 8u) dyn_offs.push_back(so);
                    }
                }
                for (uint64_t bo : dyn_offs) {
                    if (!seed_slot(bo, ait->second)) return false;
                }
            }
        }
    }

    auto &ptr_templates = pre_an.ptr_templates;
    auto &ptr_multi_bases = pre_an.ptr_multi_bases;
    auto &ptr_maybe_null = pre_an.ptr_maybe_null;
    auto &agg_ptr_fields = pre_an.agg_ptr_fields;
    auto is_better_tmpl = [](const PointerRef &cand, const PointerRef *cur) -> bool {
        return is_better_ptr_tmpl(cand, cur);
    };
    auto is_vid_maybe_null = [&](uint32_t vid) -> bool {
        if (ptr_maybe_null.count(vid)) return true;
        if (const AirConstant *c = cur_mod_->lookup_constant(&fn, vid)) {
            if (c->kind == ValueKind::ConstNull || c->kind == ValueKind::ConstUndef ||
                c->kind == ValueKind::ConstPoison ||
                (c->kind == ValueKind::ConstExprCast && c->opcode == 10u &&
                 c->type_id < cur_mod_->types.size() &&
                 cur_mod_->types[c->type_id].kind == TypeKind::Pointer)) {
                return true;
            }
        }
        return false;
    };
    auto lookup_ptr_tmpl = [&](uint32_t vid, PointerRef &out_p) -> bool {
        if (auto it = ptr_templates.find(vid); it != ptr_templates.end()) {
            out_p = it->second;
            return true;
        }
        if (const AirGlobalVar *gv = cur_mod_->lookup_global(vid)) {
            out_p = materialize_global_ptr(vid, *gv);
            ptr_templates[vid] = out_p;
            std::vector<PointerRef> bases;
            if (collect_ptr_active_bases(out_p, bases) && !bases.empty()) ptr_multi_bases[vid] = std::move(bases);
            return true;
        }
        if (const AirFunction *f = cur_mod_->lookup_function(vid)) {
            out_p = PointerRef{};
            out_p.kind = PtrKind::FunctionRef;
            out_p.fn_ref_mod = cur_mod_;
            out_p.fn_ref = f;
            ptr_templates[vid] = out_p;
            ptr_multi_bases[vid] = {out_p};
            return true;
        }
        if (const AirConstant *c = cur_mod_->lookup_constant(&fn, vid)) {
            if (c->kind == ValueKind::ConstExprCast || c->kind == ValueKind::ConstExprGep) {
                AirVal cv = materialize_constant(fn, *c);
                if (cv.is_ptr && cv.ptr.kind != PtrKind::Invalid) {
                    out_p = cv.ptr;
                    ptr_templates[vid] = out_p;
                    std::vector<PointerRef> bases;
                    if (collect_ptr_active_bases(out_p, bases) && !bases.empty()) {
                        ptr_multi_bases[vid] = std::move(bases);
                    }
                    return true;
                }
            }
        }
        return false;
    };
    auto lookup_ptr_bases = [&](uint32_t vid, std::vector<PointerRef> &out_bases) -> bool {
        if (auto it = ptr_multi_bases.find(vid); it != ptr_multi_bases.end()) {
            for (const auto &b : it->second) {
                if (!collect_ptr_active_bases(b, out_bases)) return false;
            }
            return true;
        }
        PointerRef p;
        if (lookup_ptr_tmpl(vid, p)) {
            return collect_ptr_active_bases(p, out_bases);
        }
        return true;
    };

    auto attach_agg_ptr_slots = [&](auto &self,
                                    const std::map<std::vector<uint32_t>, PrePtrSummary> &fields,
                                    std::vector<uint32_t> &path,
                                    SpillSlot &ss) -> void {
        if (ss.is_ptr_offset) {
            auto fit = fields.find(path);
            if (fit != fields.end()) {
                const PrePtrSummary &sum = fit->second;
                if (sum.maybe_null) ss.has_null_state = true;
                if (sum.has_tmpl && sum.tmpl.kind != PtrKind::Invalid && !is_synth_local_alloca(sum.tmpl)) {
                    ss.ptr_tmpl = sum.tmpl;
                    ss.ptr_tmpl.byte_offset = nullptr;
                    ss.ptr_tmpl.null_tex_cond = nullptr;
                    ss.ptr_tmpl.sel_cond = nullptr;
                    ss.has_ptr_tmpl = true;
                }
                std::vector<PointerRef> clean_bases;
                for (const auto &b : sum.bases) {
                    if (!is_synth_local_alloca(b)) collect_ptr_active_bases(b, clean_bases);
                }
                if (clean_bases.size() >= 2u) {
                    ss.multi_bases = std::move(clean_bases);
                    ss.base_id_var = create_temp_var(glsl_uint_type(), "pbase");
                }
            }
            return;
        }
        if (ss.is_agg) {
            for (uint32_t fi = 0; fi < ss.agg_children.size(); ++fi) {
                path.push_back(fi);
                self(self, fields, path, ss.agg_children[fi]);
                path.pop_back();
            }
        }
    };

    auto attach_multi_base_slot = [&](uint32_t vid, SpillSlot &ss) {
        if (ss.is_agg) {
            if (auto ait = agg_ptr_fields.find(vid); ait != agg_ptr_fields.end() && !ait->second.empty()) {
                std::vector<uint32_t> path;
                attach_agg_ptr_slots(attach_agg_ptr_slots, ait->second, path, ss);
            }
            return;
        }
        if (!ss.is_ptr_offset) return;
        if (ptr_maybe_null.count(vid)) ss.has_null_state = true;
        auto bit = ptr_multi_bases.find(vid);
        if (bit != ptr_multi_bases.end() && bit->second.size() >= 2u) {
            ss.multi_bases = bit->second;
            ss.base_id_var = create_temp_var(glsl_uint_type(), "pbase");
        }
    };

    // Allocate NIR temp slots for ALL PHI nodes (lowered to pure SSA by nir_lower_vars_to_ssa!).
    std::unordered_map<uint32_t, SpillSlot> phi_slots;
    // Map (pred_bb, succ_bb) -> list of (phi_vid, incoming_val_id)
    std::map<std::pair<uint32_t, uint32_t>, std::vector<std::pair<uint32_t, uint32_t>>> edge_copies;
    for (uint32_t bi = 0; bi < nbb; ++bi) {
        for (const auto &inst : fn.blocks[bi].insts) {
            if (inst.kind != InstKind::Phi) continue;
            SpillSlot ss;
            if (!create_spill_slot(inst.type_id, "phi", ss)) {
                return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE,
                            "unsupported aggregate/value type in PHI node");
            }
            attach_multi_base_slot(inst.value_id, ss);
            phi_slots[inst.value_id] = std::move(ss);
            for (const auto &inc : inst.phi) {
                edge_copies[{inc.bb_idx, bi}].push_back({inst.value_id, inc.val_id});
            }
        }
    }

    // Identify all non-PHI values (SSA, Pointer, or Struct/Array) defined in one BB and referenced in another BB.
    std::unordered_map<uint32_t, uint32_t> def_bb;
    std::unordered_map<uint32_t, uint32_t> def_tid;
    for (uint32_t bi = 0; bi < nbb; ++bi) {
        for (const auto &inst : fn.blocks[bi].insts) {
            if (inst.value_id != 0 && !hoisted_allocas.count(inst.value_id)) {
                def_bb[inst.value_id] = bi;
                def_tid[inst.value_id] = inst.type_id;
            }
        }
    }
    std::unordered_map<uint32_t, SpillSlot> cross_bb_spills;
    auto mark_use = [&](uint32_t use_bb, uint32_t vid) -> bool {
        auto it = def_bb.find(vid);
        if (it == def_bb.end() || it->second == use_bb) return true;
        if (phi_slots.count(vid) || cross_bb_spills.count(vid)) return true;
        const uint32_t dt = def_tid[vid];
        if (dt < cur_mod_->types.size() && cur_mod_->types[dt].kind == TypeKind::Void) return true;
        SpillSlot ss;
        if (!create_spill_slot(dt, "xbb", ss)) {
            return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE,
                        "unsupported aggregate/value type spilled across basic blocks");
        }
        attach_multi_base_slot(vid, ss);
        cross_bb_spills[vid] = std::move(ss);
        return true;
    };
    for (uint32_t bi = 0; bi < nbb; ++bi) {
        for (const auto &inst : fn.blocks[bi].insts) {
            if (inst.kind == InstKind::Phi) {
                for (const auto &inc : inst.phi) {
                    if (!mark_use(inc.bb_idx, inc.val_id)) return false;
                }
            } else {
                for (uint32_t op : inst.operands) {
                    if (!mark_use(bi, op)) return false;
                }
                if (inst.kind == InstKind::Call && !cur_mod_->lookup_function(inst.callee_val_id)) {
                    if (!mark_use(bi, inst.callee_val_id)) return false;
                }
                if (inst.kind == InstKind::Br && inst.br_is_cond) {
                    if (!mark_use(bi, inst.br_cond_val)) return false;
                }
            }
        }
    }

    // Structured CFG Emitter:
    //  - Acyclic DAGs emit as flat depth-1 `if (pc == bi)` with zero nir_loop overhead.
    //  - Reducible cyclic CFGs decompose into nested natural-loop nir_loops so all lanes
    //    reconverge at every loop exit BEFORE any post-loop barrier / implicit-LOD sam / ddx/ddy!
    //  - Irreducible regions decompose via Tarjan SCCs so post-SCC tails reconverge outside the loop,
    //    and multi-entry SCCs containing barriers/subgroups/derivatives are rejected (Contract 7).
    nir_variable *pc_var = create_temp_var(glsl_uint_type(), "cfg_pc");
    nir_store_var(&b_, pc_var, nir_imm_int(&b_, 0), 1);

    // Unified return spill slot (B1-P0.5 multi-exit pointer returns & B1-P0.6 nested struct/array returns).
    constexpr uint32_t kRetSlotVid = 0xFFFFFFFEu;
    bool has_ret_slot = false;
    SpillSlot ret_slot{};
    uint32_t ret_tid = 0;
    if (fn.func_type_id < cur_mod_->types.size()) {
        ret_tid = cur_mod_->types[fn.func_type_id].elem_type;
        if (ret_tid < cur_mod_->types.size() && cur_mod_->types[ret_tid].kind != TypeKind::Void) {
            if (create_spill_slot(ret_tid, "fn_ret", ret_slot)) {
                has_ret_slot = true;
                if (ret_slot.is_ptr_offset) {
                    std::vector<PointerRef> ret_bases;
                    PointerRef ret_tmpl{};
                    bool have_ret_tmpl = false;
                    for (uint32_t bi = 0; bi < nbb; ++bi) {
                        for (const auto &inst : fn.blocks[bi].insts) {
                            if (inst.kind != InstKind::Ret || inst.operands.empty()) continue;
                            const uint32_t rvid = inst.operands[0];
                            PointerRef rp;
                            if (lookup_ptr_tmpl(rvid, rp) && is_better_tmpl(rp, have_ret_tmpl ? &ret_tmpl : nullptr)) {
                                ret_tmpl = rp;
                                have_ret_tmpl = true;
                            }
                            if (!lookup_ptr_bases(rvid, ret_bases)) {
                                return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE,
                                            "helper pointer return exceeds 16 distinct storage bases");
                            }
                            if (is_vid_maybe_null(rvid)) ret_slot.has_null_state = true;
                        }
                    }
                    if (have_ret_tmpl) {
                        ret_tmpl.byte_offset = nullptr;
                        ret_tmpl.null_tex_cond = nullptr;
                        ret_tmpl.sel_cond = nullptr;
                        ptr_templates[kRetSlotVid] = ret_tmpl;
                        ret_slot.ptr_tmpl = ret_tmpl;
                        ret_slot.has_ptr_tmpl = true;
                    }
                    if (ret_bases.size() >= 2u) {
                        ret_slot.multi_bases = std::move(ret_bases);
                        ret_slot.base_id_var = create_temp_var(glsl_uint_type(), "ret_pbase");
                    }
                } else if (ret_slot.is_agg) {
                    std::map<std::vector<uint32_t>, PrePtrSummary> merged_ret_fields;
                    for (uint32_t bi = 0; bi < nbb; ++bi) {
                        for (const auto &inst : fn.blocks[bi].insts) {
                            if (inst.kind != InstKind::Ret || inst.operands.empty()) continue;
                            if (auto ait = agg_ptr_fields.find(inst.operands[0]); ait != agg_ptr_fields.end()) {
                                for (const auto &[path, sum] : ait->second) {
                                    bool dummy = false;
                                    if (!merge_pre_summary(merged_ret_fields[path], sum, dummy, true)) {
                                        return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE,
                                                    "helper aggregate pointer return exceeds 16 distinct storage bases");
                                    }
                                }
                            }
                        }
                    }
                    if (!merged_ret_fields.empty()) {
                        std::vector<uint32_t> path;
                        attach_agg_ptr_slots(attach_agg_ptr_slots, merged_ret_fields, path, ret_slot);
                    }
                }
            }
        }
    }

    // B1-P0.4: Check null_tex_cond FIRST before recursing into Selected leaves!
    auto eval_ptr_null_flag = [&](auto &self, const PointerRef &p) -> nir_def * {
        if (p.null_tex_cond) return p.null_tex_cond;
        if (p.kind == PtrKind::Selected && p.sel_cond && p.sel_true && p.sel_false) {
            return nir_bcsel(&b_, p.sel_cond, self(self, *p.sel_true), self(self, *p.sel_false));
        }
        return nir_imm_bool(&b_, p.is_null_tex || p.kind == PtrKind::Invalid);
    };
    auto resolve_ptr_base_id = [&](auto &self, const PointerRef &p,
                                   const std::vector<PointerRef> &bases,
                                   nir_def *&out_id) -> bool {
        if (p.kind == PtrKind::Invalid || (p.kind == PtrKind::Texture && p.is_null_tex)) {
            out_id = nir_imm_int(&b_, 0);
            return true;
        }
        if (p.kind == PtrKind::Selected && p.sel_cond && p.sel_true && p.sel_false) {
            nir_def *tid_v = nullptr, *fid_v = nullptr;
            if (!self(self, *p.sel_true, bases, tid_v) || !self(self, *p.sel_false, bases, fid_v)) return false;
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
    };
    auto build_selected_ptr_tree = [&](auto &self,
                                       const std::vector<PointerRef> &bases,
                                       size_t lo, size_t hi,
                                       nir_def *bid,
                                       nir_def *bo,
                                       nir_def *gva,
                                       uint32_t pointee_tid) -> PointerRef {
        if (lo + 1 >= hi) {
            PointerRef leaf = bases[lo];
            if (leaf.kind == PtrKind::GlobalAddr && gva) {
                leaf.global_va = gva;
                leaf.byte_offset = nir_imm_int(&b_, 0);
            } else {
                leaf.byte_offset = bo;
            }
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
        sel.sel_true = std::make_shared<PointerRef>(self(self, bases, lo, mid, bid, nullptr, gva, pointee_tid));
        sel.sel_false = std::make_shared<PointerRef>(self(self, bases, mid, hi, bid, nullptr, gva, pointee_tid));
        return sel;
    };

    std::function<bool(uint32_t, SpillSlot &, const AirVal &)> store_to_slot =
        [&](uint32_t vid, SpillSlot &ss, const AirVal &dv) -> bool {
        if (ss.is_ptr_offset && dv.is_ptr) {
            const PointerRef *cur = ss.has_ptr_tmpl
                                        ? &ss.ptr_tmpl
                                        : ((vid != 0u && ptr_templates.count(vid)) ? &ptr_templates[vid] : nullptr);
            if (is_better_tmpl(dv.ptr, cur)) {
                PointerRef tmpl = dv.ptr;
                tmpl.byte_offset = nullptr;
                tmpl.null_tex_cond = nullptr;
                tmpl.sel_cond = nullptr;
                ss.ptr_tmpl = tmpl;
                ss.has_ptr_tmpl = true;
                if (vid != 0u) ptr_templates[vid] = tmpl;
            }
            if (dv.ptr.null_tex_cond || dv.ptr.is_null_tex || dv.ptr.kind == PtrKind::Invalid) {
                ss.has_null_state = true;
            }
            nir_store_var(&b_, ss.var, dv.ptr.byte_offset ? dv.ptr.byte_offset : nir_imm_int(&b_, 0), 1);
            if (ss.global_va_var) {
                if (dv.ptr.kind == PtrKind::GlobalAddr) {
                    nir_store_var(&b_, ss.global_va_var, effective_global_va(dv.ptr), 1);
                } else if (dv.ptr.kind == PtrKind::Invalid) {
                    nir_store_var(&b_, ss.global_va_var, nir_imm_int64(&b_, 0), 1);
                }
            }
            if (ss.base_id_var && !ss.multi_bases.empty()) {
                nir_def *bid = nullptr;
                if (!resolve_ptr_base_id(resolve_ptr_base_id, dv.ptr, ss.multi_bases, bid)) return false;
                nir_store_var(&b_, ss.base_id_var, bid, 1);
                if (ss.null_tex_var) {
                    nir_store_var(&b_, ss.null_tex_var, eval_ptr_null_flag(eval_ptr_null_flag, dv.ptr), 1);
                }
            } else if (ss.null_tex_var) {
                nir_def *flag = nullptr;
                if (dv.ptr.kind == PtrKind::Selected) {
                    flag = dv.ptr.sel_cond ? dv.ptr.sel_cond : nir_imm_false(&b_);
                } else {
                    flag = eval_ptr_null_flag(eval_ptr_null_flag, dv.ptr);
                }
                nir_store_var(&b_, ss.null_tex_var, flag, 1);
            }
        } else if (ss.is_agg && dv.is_agg) {
            for (size_t fi = 0; fi < ss.agg_children.size() && fi < dv.agg.size(); ++fi) {
                if (!store_to_slot(0u, ss.agg_children[fi], dv.agg[fi])) return false;
            }
        } else if (ss.var && dv.ssa) {
            nir_store_var(&b_, ss.var, dv.ssa, (1u << dv.ssa->num_components) - 1u);
        }
        return true;
    };

    std::function<bool(uint32_t, const SpillSlot &, AirVal &)> load_from_slot =
        [&](uint32_t vid, const SpillSlot &ss, AirVal &out_av) -> bool {
        out_av = AirVal{};
        out_av.type_id = ss.type_id;
        if (ss.is_ptr_offset) {
            if (ss.base_id_var && ss.multi_bases.size() >= 2u) {
                nir_def *bid = nir_load_var(&b_, ss.base_id_var);
                nir_def *bo = nir_load_var(&b_, ss.var);
                nir_def *gva = ss.global_va_var ? nir_load_var(&b_, ss.global_va_var) : nullptr;
                const uint32_t ptid = (ss.type_id < cur_mod_->types.size() &&
                                       cur_mod_->types[ss.type_id].kind == TypeKind::Pointer)
                                          ? cur_mod_->types[ss.type_id].elem_type
                                          : 0u;
                out_av.is_ptr = true;
                out_av.ptr = build_selected_ptr_tree(build_selected_ptr_tree,
                                                     ss.multi_bases, 0u, ss.multi_bases.size(),
                                                     bid, bo, gva, ptid);
                if (ss.null_tex_var && ss.has_null_state) {
                    out_av.ptr.null_tex_cond = nir_load_var(&b_, ss.null_tex_var);
                }
                return true;
            }
            const PointerRef *tmpl_p = nullptr;
            if (ss.has_ptr_tmpl) {
                tmpl_p = &ss.ptr_tmpl;
            } else if (vid != 0u) {
                auto tit = ptr_templates.find(vid);
                if (tit != ptr_templates.end()) tmpl_p = &tit->second;
            }
            if (!tmpl_p) {
                if (ss.has_null_state || (vid != 0u && ptr_maybe_null.count(vid))) {
                    out_av.is_ptr = true;
                    out_av.ptr.kind = PtrKind::Invalid;
                    out_av.ptr.is_null_or_dead_const = true;
                    out_av.ptr.byte_offset = nir_imm_int(&b_, 0);
                    if (ss.null_tex_var) {
                        out_av.ptr.null_tex_cond = nir_load_var(&b_, ss.null_tex_var);
                    }
                    return true;
                }
                return false;
            }
            out_av.is_ptr = true;
            out_av.ptr = *tmpl_p;
            if (out_av.ptr.kind == PtrKind::GlobalAddr && ss.global_va_var) {
                out_av.ptr.global_va = nir_load_var(&b_, ss.global_va_var);
                out_av.ptr.byte_offset = nir_imm_int(&b_, 0);
            } else {
                out_av.ptr.byte_offset = nir_load_var(&b_, ss.var);
            }
            if (out_av.ptr.kind == PtrKind::VisibleFuncPtr) {
                out_av.ptr.vft_index = out_av.ptr.byte_offset;
            } else if (out_av.ptr.kind == PtrKind::Selected && ss.null_tex_var) {
                out_av.ptr.sel_cond = nir_load_var(&b_, ss.null_tex_var);
            } else if (ss.null_tex_var && (ss.has_null_state || out_av.ptr.kind == PtrKind::Texture)) {
                out_av.ptr.null_tex_cond = nir_load_var(&b_, ss.null_tex_var);
            }
            return true;
        }
        if (ss.is_agg) {
            out_av.is_agg = true;
            out_av.agg.resize(ss.agg_children.size());
            for (size_t fi = 0; fi < ss.agg_children.size(); ++fi) {
                if (!load_from_slot(0u, ss.agg_children[fi], out_av.agg[fi])) {
                    out_av.agg[fi] = make_zero_val(ss.agg_children[fi].type_id);
                }
            }
            return true;
        }
        if (ss.var) {
            out_av.ssa = nir_load_var(&b_, ss.var);
            return true;
        }
        return false;
    };

    struct ConstScalar {
        uint64_t val = 0;
        uint32_t bit_size = 32;
    };
    struct PhiConstState {
        bool has_val = false;
        bool dynamic = false;
        uint64_t val = 0;
        uint32_t bit_size = 32;
    };
    std::unordered_map<uint32_t, ConstScalar> xbb_const_scalar;
    std::unordered_map<uint32_t, ConstScalar> finalized_const_phis;
    std::unordered_map<uint32_t, PhiConstState> phi_const_state;

    auto emit_edge_copies = [&](uint32_t from_bb, uint32_t to_bb,
                                const std::unordered_map<uint32_t, AirVal> &bb_vals,
                                bool track_const) -> bool {
        auto it = edge_copies.find({from_bb, to_bb});
        if (it == edge_copies.end()) return true;
        for (const auto &[phi_vid, inc_vid] : it->second) {
            auto ps = phi_slots.find(phi_vid);
            if (ps == phi_slots.end()) continue;
            AirVal av = get_val(fn, bb_vals, inc_vid);
            if (!store_to_slot(phi_vid, ps->second, av)) return false;
            if (track_const && !ps->second.is_ptr_offset && !ps->second.is_agg && ps->second.var) {
                auto &st = phi_const_state[phi_vid];
                uint64_t cv = 0;
                if (!st.dynamic && av.ssa && av.ssa->num_components == 1 && eval_const_u64(av.ssa, cv)) {
                    if (!st.has_val) {
                        st.has_val = true;
                        st.val = cv;
                        st.bit_size = av.ssa->bit_size;
                    } else if (st.val != cv || st.bit_size != av.ssa->bit_size) {
                        st.dynamic = true;
                    }
                } else {
                    st.dynamic = true;
                }
            } else {
                phi_const_state[phi_vid].dynamic = true;
            }
        }
        return true;
    };

    // Compute exact per-block needed PHI & cross-BB spill sets so we ONLY load variables
    // actually used in block `bi` (avoids O(B * V) dead nir_load_vars on 750-block uber-shaders!).
    std::vector<std::vector<uint32_t>> bb_needed_phis(nbb);
    std::vector<std::vector<uint32_t>> bb_needed_spills(nbb);
    for (uint32_t bi = 0; bi < nbb; ++bi) {
        std::unordered_set<uint32_t> seen_phi, seen_spill;
        auto need = [&](uint32_t vid) {
            if (phi_slots.count(vid) && seen_phi.insert(vid).second) bb_needed_phis[bi].push_back(vid);
            else if (cross_bb_spills.count(vid) && seen_spill.insert(vid).second) bb_needed_spills[bi].push_back(vid);
        };
        for (const auto &inst : fn.blocks[bi].insts) {
            if (inst.kind == InstKind::Phi) continue;
            for (uint32_t op : inst.operands) need(op);
            if (inst.kind == InstKind::Call && !cur_mod_->lookup_function(inst.callee_val_id)) {
                need(inst.callee_val_id);
            }
            if (inst.kind == InstKind::Br && inst.br_is_cond) need(inst.br_cond_val);
        }
        // Outgoing edge copies from `bi` also read `inc_vid` at the end of `bi`!
        for (auto it = edge_copies.lower_bound({bi, 0u});
             it != edge_copies.end() && it->first.first == bi; ++it) {
            for (const auto &[phi_vid, inc_vid] : it->second) {
                (void)phi_vid;
                need(inc_vid);
            }
        }
    }

    // Sound Sparse Conditional Constant Propagation (SCCP) FC-pruning pre-pass:
    // Evaluates scalar constants (incoming constant args, AirConstant, FuncConstGlobal,
    // immutable static-init const_global_shadow_ predicates, air.is_function_constant_defined,
    // air.normalize_function_constant_predicate, and scalar BinOp/Cmp/Cast/Select/Phi) strictly
    // over executable CFG edges BEFORE constructing cfg_succs. This prunes dead FC-guarded
    // branches (including dead external/visible function calls & dead loops) even in cyclic CFGs!
    enum class SccpKind : uint8_t { Top = 0, Const = 1, Bottom = 2 };
    struct SccpVal {
        SccpKind kind = SccpKind::Top;
        uint64_t val = 0;
        uint32_t bit_size = 32;
    };
    auto sccp_int_bits = [&](uint32_t tid) -> uint32_t {
        if (tid >= cur_mod_->types.size()) return 0u;
        const AirType &t = cur_mod_->types[tid];
        if (t.kind != TypeKind::Integer || t.bit_width == 0u || t.bit_width > 64u) return 0u;
        return t.bit_width;
    };
    auto sccp_sext = [](uint64_t v, uint32_t bs) -> int64_t {
        if (bs == 0u || bs >= 64u) return static_cast<int64_t>(v);
        const uint64_t m = (uint64_t(1) << bs) - 1u;
        v &= m;
        if (v & (uint64_t(1) << (bs - 1u))) v |= ~m;
        return static_cast<int64_t>(v);
    };
    auto sccp_meet = [](const SccpVal &a, const SccpVal &b) -> SccpVal {
        if (a.kind == SccpKind::Top) return b;
        if (b.kind == SccpKind::Top) return a;
        if (a.kind == SccpKind::Bottom || b.kind == SccpKind::Bottom) {
            return SccpVal{SccpKind::Bottom, 0, a.bit_size};
        }
        if (a.val == b.val && a.bit_size == b.bit_size) return a;
        return SccpVal{SccpKind::Bottom, 0, a.bit_size};
    };

    std::unordered_map<uint32_t, SccpVal> sccp_vals;
    std::unordered_map<uint32_t, uint32_t> sccp_global_ptr;
    auto resolve_sccp_global = [&](auto &self, uint32_t vid, int depth) -> uint32_t {
        if (depth > 8) return UINT32_MAX;
        if (cur_mod_->lookup_global(vid)) return vid;
        if (auto it = sccp_global_ptr.find(vid); it != sccp_global_ptr.end()) return it->second;
        if (const AirConstant *c = cur_mod_->lookup_constant(&fn, vid)) {
            if (c->kind == ValueKind::ConstExprCast && !c->elems.empty()) {
                return self(self, c->elems[0], depth + 1);
            }
            if (c->kind == ValueKind::ConstExprGep && !c->elems.empty()) {
                bool all_zero = true;
                for (size_t i = 1; i < c->elems.size(); ++i) {
                    const AirConstant *ic = cur_mod_->lookup_constant(&fn, c->elems[i]);
                    if (!ic || (ic->kind != ValueKind::ConstNull &&
                                !(ic->kind == ValueKind::ConstInt && ic->int_val == 0))) {
                        all_zero = false;
                        break;
                    }
                }
                if (all_zero) return self(self, c->elems[0], depth + 1);
            }
        }
        return UINT32_MAX;
    };

    // Track any non-FC globals potentially written inside `fn` (including through Cast/Gep/Select/Phi)
    // so const_global_shadow_ folds stay 100% sound.
    std::unordered_map<uint32_t, std::unordered_set<uint32_t>> pre_gptr;
    auto collect_pre_g = [&](uint32_t vid, std::unordered_set<uint32_t> &dst) {
        const uint32_t g = resolve_sccp_global(resolve_sccp_global, vid, 0);
        if (g != UINT32_MAX) dst.insert(g);
        if (auto it = pre_gptr.find(vid); it != pre_gptr.end()) {
            dst.insert(it->second.begin(), it->second.end());
        }
    };
    for (int pass = 0; pass < 4; ++pass) {
        bool ch = false;
        for (uint32_t bi = 0; bi < nbb; ++bi) {
            for (const auto &inst : fn.blocks[bi].insts) {
                if (inst.value_id == 0u) continue;
                std::unordered_set<uint32_t> tmp;
                if ((inst.kind == InstKind::Cast || inst.kind == InstKind::Gep) && !inst.operands.empty()) {
                    collect_pre_g(inst.operands[0], tmp);
                } else if (inst.kind == InstKind::Select && inst.operands.size() >= 3u) {
                    collect_pre_g(inst.operands[1], tmp);
                    collect_pre_g(inst.operands[2], tmp);
                } else if (inst.kind == InstKind::Phi) {
                    for (const auto &inc : inst.phi) collect_pre_g(inc.val_id, tmp);
                }
                if (!tmp.empty()) {
                    auto &dst = pre_gptr[inst.value_id];
                    const size_t before = dst.size();
                    dst.insert(tmp.begin(), tmp.end());
                    if (dst.size() != before) ch = true;
                }
            }
        }
        if (!ch) break;
    }
    std::unordered_set<uint32_t> sccp_mutated_globals;
    auto mark_mut_g = [&](uint32_t vid) { collect_pre_g(vid, sccp_mutated_globals); };
    for (uint32_t bi = 0; bi < nbb; ++bi) {
        for (const auto &inst : fn.blocks[bi].insts) {
            if ((inst.kind == InstKind::Store || inst.kind == InstKind::AtomicRmw ||
                 inst.kind == InstKind::CmpXchg) &&
                !inst.operands.empty()) {
                mark_mut_g(inst.operands[0]);
            } else if (inst.kind == InstKind::Call) {
                const AirFunction *cf = cur_mod_->lookup_function(inst.callee_val_id);
                if (!cf || cf->name != "air.is_function_constant_defined") {
                    for (uint32_t op : inst.operands) mark_mut_g(op);
                }
            }
        }
    }

    auto try_eval_sccp_global = [&](uint32_t gvid, uint32_t dst_tid, SccpVal &out_sv) -> bool {
        const uint32_t bs = sccp_int_bits(dst_tid);
        if (bs == 0u) return false;
        const uint32_t nbytes = (bs == 1u) ? 1u : std::max<uint32_t>(1u, (bs + 7u) / 8u);
        const uint64_t mask = mask_for_bits(bs);

        // 1. Direct function constant global (always immutable)
        if (auto fcit = cur_mod_->global_to_fc_index.find(gvid); fcit != cur_mod_->global_to_fc_index.end()) {
            auto it = cur_func_constants_->find(fcit->second);
            uint64_t raw = 0u;
            if (it != cur_func_constants_->end()) {
                const FuncConstBinding &fb = it->second;
                const size_t valid = (fb.size > 0 && fb.size <= sizeof(fb.data))
                                         ? static_cast<size_t>(fb.size)
                                         : sizeof(fb.data);
                const size_t cp = std::min<size_t>(std::min<size_t>(nbytes, 8u), valid);
                if (cp > 0) std::memcpy(&raw, fb.data, cp);
            }
            const uint64_t v = (bs == 1u) ? ((raw & 0xFFu) ? 1u : 0u) : (raw & mask);
            out_sv = SccpVal{SccpKind::Const, v, bs};
            return true;
        }
        if (in_static_init_ || sccp_mutated_globals.count(gvid)) return false;

        // 2. Derived static_init global tracked in const_global_shadow_ (e.g. __metal_implicit_fc_pred_*)
        const std::pair<const AirModule *, uint32_t> gkey{cur_mod_, gvid};
        if (auto pit = const_global_ptrs_.find(gkey); pit != const_global_ptrs_.end() && pit->second.local_var) {
            auto sit = const_global_shadow_.find(pit->second.local_var);
            if (sit != const_global_shadow_.end() && static_cast<size_t>(nbytes) <= sit->second.size() * 4u) {
                uint64_t raw = 0u;
                for (uint32_t bi = 0; bi < nbytes && bi < 8u; ++bi) {
                    const uint32_t w = sit->second[bi / 4u];
                    const uint8_t b = static_cast<uint8_t>((w >> ((bi % 4u) * 8u)) & 0xFFu);
                    raw |= static_cast<uint64_t>(b) << (bi * 8u);
                }
                const uint64_t v = (bs == 1u) ? ((raw & 0xFFu) ? 1u : 0u) : (raw & mask);
                out_sv = SccpVal{SccpKind::Const, v, bs};
                return true;
            }
            return false;
        }

        // 3. Immutable static constant global with scalar integer initializer
        const AirGlobalVar *gv = cur_mod_->lookup_global(gvid);
        if (gv && gv->is_const && gv->init_val_id > 0) {
            if (const AirConstant *ic = cur_mod_->lookup_constant(nullptr, gv->init_val_id - 1u)) {
                if (ic->kind == ValueKind::ConstNull) {
                    out_sv = SccpVal{SccpKind::Const, 0u, bs};
                    return true;
                }
                if (ic->kind == ValueKind::ConstInt) {
                    const uint64_t raw = static_cast<uint64_t>(ic->int_val);
                    const uint64_t v = (bs == 1u) ? ((raw & 0xFFu) ? 1u : 0u) : (raw & mask);
                    out_sv = SccpVal{SccpKind::Const, v, bs};
                    return true;
                }
            }
        }
        return false;
    };

    // Seed SCCP from constant incoming arguments in `vals` (enables FC pruning inside inlined helpers!).
    for (const auto &[vid, av] : vals) {
        if (!av.is_ptr && !av.is_agg && av.ssa && av.ssa->num_components == 1) {
            uint64_t cv = 0;
            if (eval_const_u64(av.ssa, cv)) {
                uint32_t bs = sccp_int_bits(av.type_id);
                if (bs == 0u && av.ssa->bit_size >= 1u && av.ssa->bit_size <= 64u) bs = av.ssa->bit_size;
                if (bs > 0u) {
                    sccp_vals[vid] = SccpVal{SccpKind::Const, cv & mask_for_bits(bs), bs};
                    continue;
                }
            }
        }
        sccp_vals[vid] = SccpVal{SccpKind::Bottom, 0, 32};
    }

    auto get_sccp_val = [&](uint32_t vid) -> SccpVal {
        if (auto it = sccp_vals.find(vid); it != sccp_vals.end()) return it->second;
        if (const AirConstant *c = cur_mod_->lookup_constant(&fn, vid)) {
            const uint32_t bs = sccp_int_bits(c->type_id);
            if (bs > 0u) {
                if (c->kind == ValueKind::ConstInt) {
                    return SccpVal{SccpKind::Const, static_cast<uint64_t>(c->int_val) & mask_for_bits(bs), bs};
                }
                if (c->kind == ValueKind::ConstNull) {
                    return SccpVal{SccpKind::Const, 0u, bs};
                }
            }
            return SccpVal{SccpKind::Bottom, 0, 32};
        }
        if (def_bb.count(vid)) return SccpVal{SccpKind::Top, 0, 32};
        return SccpVal{SccpKind::Bottom, 0, 32};
    };

    auto update_sccp_val = [&](uint32_t vid, const SccpVal &nv) -> bool {
        if (vid == 0u || nv.kind == SccpKind::Top) return false;
        auto it = sccp_vals.find(vid);
        if (it == sccp_vals.end()) {
            sccp_vals.emplace(vid, nv);
            return true;
        }
        const SccpVal merged = sccp_meet(it->second, nv);
        if (merged.kind != it->second.kind || merged.val != it->second.val || merged.bit_size != it->second.bit_size) {
            it->second = merged;
            return true;
        }
        return false;
    };

    std::vector<uint8_t> sccp_bb_exec(nbb, 0);
    std::set<std::pair<uint32_t, uint32_t>> sccp_exec_edges;
    if (nbb > 0) sccp_bb_exec[0] = 1;

    auto mark_sccp_edge = [&](uint32_t u, uint32_t v) -> bool {
        if (v >= nbb) return false;
        bool ch = sccp_exec_edges.insert({u, v}).second;
        if (!sccp_bb_exec[v]) {
            sccp_bb_exec[v] = 1;
            ch = true;
        }
        return ch;
    };

    const size_t sccp_max_iters = std::min<size_t>(nbb * 16u + 64u, 2048u);
    bool sccp_converged = false;
    for (size_t iter = 0; iter < sccp_max_iters; ++iter) {
        bool changed = false;
        for (uint32_t bi = 0; bi < nbb; ++bi) {
            if (!sccp_bb_exec[bi]) continue;
            for (const auto &inst : fn.blocks[bi].insts) {
                switch (inst.kind) {
                    case InstKind::Phi: {
                        const uint32_t bs = sccp_int_bits(inst.type_id);
                        if (bs == 0u) {
                            changed |= update_sccp_val(inst.value_id, SccpVal{SccpKind::Bottom, 0, 32});
                            break;
                        }
                        SccpVal acc{SccpKind::Top, 0, bs};
                        for (const auto &inc : inst.phi) {
                            if (!sccp_exec_edges.count({inc.bb_idx, bi})) continue;
                            SccpVal iv = get_sccp_val(inc.val_id);
                            if (iv.kind == SccpKind::Const) {
                                iv.bit_size = bs;
                                iv.val &= mask_for_bits(bs);
                            }
                            acc = sccp_meet(acc, iv);
                        }
                        changed |= update_sccp_val(inst.value_id, acc);
                        break;
                    }
                    case InstKind::Load: {
                        SccpVal lv{SccpKind::Bottom, 0, 32};
                        if (!inst.operands.empty()) {
                            const uint32_t g = resolve_sccp_global(resolve_sccp_global, inst.operands[0], 0);
                            if (g != UINT32_MAX) {
                                (void)try_eval_sccp_global(g, inst.type_id, lv);
                            }
                        }
                        changed |= update_sccp_val(inst.value_id, lv);
                        break;
                    }
                    case InstKind::Gep: {
                        if (!inst.operands.empty() && inst.value_id != 0u) {
                            const uint32_t g = resolve_sccp_global(resolve_sccp_global, inst.operands[0], 0);
                            if (g != UINT32_MAX) {
                                bool all_zero = true;
                                for (size_t i = 1; i < inst.operands.size(); ++i) {
                                    const SccpVal iv = get_sccp_val(inst.operands[i]);
                                    if (iv.kind != SccpKind::Const || iv.val != 0u) {
                                        all_zero = false;
                                        break;
                                    }
                                }
                                if (all_zero && sccp_global_ptr.emplace(inst.value_id, g).second) changed = true;
                            }
                        }
                        changed |= update_sccp_val(inst.value_id, SccpVal{SccpKind::Bottom, 0, 32});
                        break;
                    }
                    case InstKind::Cast: {
                        if ((inst.opcode == 11 || inst.opcode == 12 || inst.opcode == 0xFFFFu) &&
                            !inst.operands.empty() && inst.value_id != 0u) {
                            const uint32_t g = resolve_sccp_global(resolve_sccp_global, inst.operands[0], 0);
                            if (g != UINT32_MAX && sccp_global_ptr.emplace(inst.value_id, g).second) changed = true;
                        }
                        const uint32_t dbs = sccp_int_bits(inst.type_id);
                        if (dbs == 0u || inst.operands.empty()) {
                            changed |= update_sccp_val(inst.value_id, SccpVal{SccpKind::Bottom, 0, 32});
                            break;
                        }
                        const SccpVal sv = get_sccp_val(inst.operands[0]);
                        if (sv.kind == SccpKind::Top) break;
                        if (sv.kind == SccpKind::Bottom) {
                            changed |= update_sccp_val(inst.value_id, SccpVal{SccpKind::Bottom, 0, dbs});
                            break;
                        }
                        SccpVal out{SccpKind::Bottom, 0, dbs};
                        const uint64_t dm = mask_for_bits(dbs);
                        if (inst.opcode == 0 || inst.opcode == 1 || inst.opcode == 0xFFFFu ||
                            (inst.opcode == 11 && sv.bit_size == dbs)) {
                            out = SccpVal{SccpKind::Const, sv.val & dm, dbs};
                        } else if (inst.opcode == 2) {
                            out = SccpVal{SccpKind::Const, static_cast<uint64_t>(sccp_sext(sv.val, sv.bit_size)) & dm, dbs};
                        }
                        changed |= update_sccp_val(inst.value_id, out);
                        break;
                    }
                    case InstKind::BinOp: {
                        const uint32_t bs = sccp_int_bits(inst.type_id);
                        if (bs == 0u || inst.operands.size() < 2u) {
                            changed |= update_sccp_val(inst.value_id, SccpVal{SccpKind::Bottom, 0, 32});
                            break;
                        }
                        const uint64_t mask = mask_for_bits(bs);
                        const SccpVal a = get_sccp_val(inst.operands[0]);
                        const SccpVal b = get_sccp_val(inst.operands[1]);
                        // Short-circuit identities (e.g. `hasColorProgram && runtimeCond` -> false)
                        if (inst.opcode == 10 &&
                            ((a.kind == SccpKind::Const && (a.val & mask) == 0u) ||
                             (b.kind == SccpKind::Const && (b.val & mask) == 0u))) {
                            changed |= update_sccp_val(inst.value_id, SccpVal{SccpKind::Const, 0u, bs});
                            break;
                        }
                        if (inst.opcode == 11 &&
                            ((a.kind == SccpKind::Const && (a.val & mask) == mask) ||
                             (b.kind == SccpKind::Const && (b.val & mask) == mask))) {
                            changed |= update_sccp_val(inst.value_id, SccpVal{SccpKind::Const, mask, bs});
                            break;
                        }
                        if (inst.opcode == 2 &&
                            ((a.kind == SccpKind::Const && (a.val & mask) == 0u) ||
                             (b.kind == SccpKind::Const && (b.val & mask) == 0u))) {
                            changed |= update_sccp_val(inst.value_id, SccpVal{SccpKind::Const, 0u, bs});
                            break;
                        }
                        if (a.kind == SccpKind::Bottom || b.kind == SccpKind::Bottom) {
                            changed |= update_sccp_val(inst.value_id, SccpVal{SccpKind::Bottom, 0, bs});
                            break;
                        }
                        if (a.kind == SccpKind::Top || b.kind == SccpKind::Top) break;
                        const uint64_t ua = a.val & mask, ub = b.val & mask;
                        bool ok = true;
                        uint64_t rv = 0u;
                        switch (inst.opcode) {
                            case 0: rv = (ua + ub) & mask; break;
                            case 1: rv = (ua - ub) & mask; break;
                            case 2: rv = (ua * ub) & mask; break;
                            case 3: if (ub == 0u) ok = false; else rv = (ua / ub) & mask; break;
                            case 4: {
                                const int64_t sa = sccp_sext(ua, bs), sb = sccp_sext(ub, bs);
                                if (sb == 0 || (sb == -1 && sa == std::numeric_limits<int64_t>::min())) ok = false;
                                else rv = static_cast<uint64_t>(sa / sb) & mask;
                                break;
                            }
                            case 5: if (ub == 0u) ok = false; else rv = (ua % ub) & mask; break;
                            case 6: {
                                const int64_t sa = sccp_sext(ua, bs), sb = sccp_sext(ub, bs);
                                if (sb == 0 || (sb == -1 && sa == std::numeric_limits<int64_t>::min())) ok = false;
                                else rv = static_cast<uint64_t>(sa % sb) & mask;
                                break;
                            }
                            case 7: if (ub >= bs) ok = false; else rv = (ua << ub) & mask; break;
                            case 8: if (ub >= bs) ok = false; else rv = (ua >> ub) & mask; break;
                            case 9: if (ub >= bs) ok = false; else rv = static_cast<uint64_t>(sccp_sext(ua, bs) >> ub) & mask; break;
                            case 10: rv = (ua & ub) & mask; break;
                            case 11: rv = (ua | ub) & mask; break;
                            case 12: rv = (ua ^ ub) & mask; break;
                            default: ok = false; break;
                        }
                        changed |= update_sccp_val(
                            inst.value_id, ok ? SccpVal{SccpKind::Const, rv, bs} : SccpVal{SccpKind::Bottom, 0, bs});
                        break;
                    }
                    case InstKind::Cmp: {
                        if (inst.opcode < 32 || inst.opcode > 41 || inst.operands.size() < 2u ||
                            sccp_int_bits(inst.type_id) != 1u) {
                            changed |= update_sccp_val(inst.value_id, SccpVal{SccpKind::Bottom, 0, 1});
                            break;
                        }
                        const SccpVal a = get_sccp_val(inst.operands[0]);
                        const SccpVal b = get_sccp_val(inst.operands[1]);
                        if (a.kind == SccpKind::Bottom || b.kind == SccpKind::Bottom) {
                            changed |= update_sccp_val(inst.value_id, SccpVal{SccpKind::Bottom, 0, 1});
                            break;
                        }
                        if (a.kind == SccpKind::Top || b.kind == SccpKind::Top) break;
                        const uint32_t bs = a.bit_size;
                        if (bs == 0u || bs != b.bit_size) {
                            changed |= update_sccp_val(inst.value_id, SccpVal{SccpKind::Bottom, 0, 1});
                            break;
                        }
                        const uint64_t m = mask_for_bits(bs);
                        const uint64_t ua = a.val & m, ub = b.val & m;
                        const int64_t sa = sccp_sext(ua, bs), sb = sccp_sext(ub, bs);
                        bool r = false;
                        switch (inst.opcode) {
                            case 32: r = (ua == ub); break;
                            case 33: r = (ua != ub); break;
                            case 34: r = (ua > ub); break;
                            case 35: r = (ua >= ub); break;
                            case 36: r = (ua < ub); break;
                            case 37: r = (ua <= ub); break;
                            case 38: r = (sa > sb); break;
                            case 39: r = (sa >= sb); break;
                            case 40: r = (sa < sb); break;
                            case 41: r = (sa <= sb); break;
                            default: break;
                        }
                        changed |= update_sccp_val(inst.value_id, SccpVal{SccpKind::Const, r ? 1u : 0u, 1});
                        break;
                    }
                    case InstKind::Select: {
                        const uint32_t bs = sccp_int_bits(inst.type_id);
                        if (bs == 0u || inst.operands.size() < 3u) {
                            changed |= update_sccp_val(inst.value_id, SccpVal{SccpKind::Bottom, 0, 32});
                            break;
                        }
                        const SccpVal cv = get_sccp_val(inst.operands[0]);
                        if (cv.kind == SccpKind::Top) break;
                        if (cv.kind == SccpKind::Const) {
                            SccpVal picked = get_sccp_val((cv.val & 1u) ? inst.operands[1] : inst.operands[2]);
                            if (picked.kind == SccpKind::Const) {
                                picked.bit_size = bs;
                                picked.val &= mask_for_bits(bs);
                            }
                            changed |= update_sccp_val(inst.value_id, picked);
                        } else {
                            const SccpVal tv = get_sccp_val(inst.operands[1]);
                            const SccpVal fv = get_sccp_val(inst.operands[2]);
                            changed |= update_sccp_val(inst.value_id, sccp_meet(tv, fv));
                        }
                        break;
                    }
                    case InstKind::Call: {
                        const AirFunction *cf = cur_mod_->lookup_function(inst.callee_val_id);
                        if (cf && cf->name == "air.is_function_constant_defined") {
                            if (!inst.operands.empty()) {
                                const uint32_t g = resolve_sccp_global(resolve_sccp_global, inst.operands[0], 0);
                                if (g != UINT32_MAX) {
                                    auto fcit = cur_mod_->global_to_fc_index.find(g);
                                    const bool defined = (fcit != cur_mod_->global_to_fc_index.end()) &&
                                                         (cur_func_constants_->find(fcit->second) !=
                                                          cur_func_constants_->end());
                                    changed |= update_sccp_val(
                                        inst.value_id, SccpVal{SccpKind::Const, defined ? 1u : 0u, 1});
                                    break;
                                }
                            }
                            changed |= update_sccp_val(inst.value_id, SccpVal{SccpKind::Bottom, 0, 1});
                            break;
                        }
                        if (cf && starts_with(cf->name, "air.normalize_function_constant_predicate")) {
                            const uint32_t dbs = sccp_int_bits(inst.type_id);
                            if (dbs > 0u && !inst.operands.empty()) {
                                const SccpVal sv = get_sccp_val(inst.operands[0]);
                                if (sv.kind == SccpKind::Top) break;
                                if (sv.kind == SccpKind::Const) {
                                    changed |= update_sccp_val(
                                        inst.value_id, SccpVal{SccpKind::Const, (sv.val != 0u) ? 1u : 0u, dbs});
                                    break;
                                }
                            }
                            changed |= update_sccp_val(inst.value_id, SccpVal{SccpKind::Bottom, 0, dbs ? dbs : 1u});
                            break;
                        }
                        if (inst.value_id != 0u) {
                            changed |= update_sccp_val(inst.value_id, SccpVal{SccpKind::Bottom, 0, 32});
                        }
                        break;
                    }
                    case InstKind::Br: {
                        if (!inst.br_is_cond) {
                            changed |= mark_sccp_edge(bi, inst.br_true_bb);
                        } else {
                            const SccpVal cv = get_sccp_val(inst.br_cond_val);
                            if (cv.kind == SccpKind::Const) {
                                changed |= mark_sccp_edge(bi, (cv.val & 1u) ? inst.br_true_bb : inst.br_false_bb);
                            } else if (cv.kind == SccpKind::Bottom) {
                                changed |= mark_sccp_edge(bi, inst.br_true_bb);
                                changed |= mark_sccp_edge(bi, inst.br_false_bb);
                            }
                        }
                        break;
                    }
                    case InstKind::Switch: {
                        if (inst.operands.empty()) {
                            changed |= mark_sccp_edge(bi, inst.br_false_bb);
                            break;
                        }
                        const SccpVal sv = get_sccp_val(inst.operands[0]);
                        if (sv.kind == SccpKind::Const) {
                            const uint64_t sm = mask_for_bits(sv.bit_size);
                            uint32_t target = inst.br_false_bb;
                            for (const auto &sc : inst.sw_cases) {
                                if ((sc.val & sm) == (sv.val & sm)) {
                                    target = sc.bb_idx;
                                    break;
                                }
                            }
                            changed |= mark_sccp_edge(bi, target);
                        } else if (sv.kind == SccpKind::Bottom) {
                            changed |= mark_sccp_edge(bi, inst.br_false_bb);
                            for (const auto &sc : inst.sw_cases) changed |= mark_sccp_edge(bi, sc.bb_idx);
                        }
                        break;
                    }
                    default:
                        if (inst.value_id != 0u) {
                            changed |= update_sccp_val(inst.value_id, SccpVal{SccpKind::Bottom, 0, 32});
                        }
                        break;
                }
            }
        }
        if (!changed) {
            // Soundness guard: if any executable terminator still references a Top value
            // (e.g., self-referential unseeded PHI), promote it to Bottom and continue.
            bool promoted = false;
            for (uint32_t bi = 0; bi < nbb; ++bi) {
                if (!sccp_bb_exec[bi] || fn.blocks[bi].insts.empty()) continue;
                const auto &term = fn.blocks[bi].insts.back();
                if (term.kind == InstKind::Br && term.br_is_cond &&
                    get_sccp_val(term.br_cond_val).kind == SccpKind::Top) {
                    promoted |= update_sccp_val(term.br_cond_val, SccpVal{SccpKind::Bottom, 0, 1});
                } else if (term.kind == InstKind::Switch && !term.operands.empty() &&
                           get_sccp_val(term.operands[0]).kind == SccpKind::Top) {
                    promoted |= update_sccp_val(term.operands[0], SccpVal{SccpKind::Bottom, 0, 32});
                }
            }
            if (!promoted) {
                sccp_converged = true;
                break;
            }
        }
    }

    // Check reachability from BB0 & run Kahn's topological sort to detect acyclic DAGs!
    // Acyclic DAGs (including 754-block QuartzCore uber-shaders!) emit as a flat, depth-1
    // sequence of `if (pc == bi)` with NO nir_loop, so nir_lower_vars_to_ssa + nir_opt_dead_cf
    // collapses dead FC branches in milliseconds!
    std::vector<std::vector<uint32_t>> cfg_succs(nbb);
    for (uint32_t bi = 0; bi < nbb; ++bi) {
        if (fn.blocks[bi].insts.empty()) continue;
        if (sccp_converged && !sccp_bb_exec[bi]) continue;
        const auto &term = fn.blocks[bi].insts.back();
        auto add_s = [&](uint32_t s) {
            if (s >= nbb) return;
            if (sccp_converged && !sccp_exec_edges.count({bi, s})) return;
            if (std::find(cfg_succs[bi].begin(), cfg_succs[bi].end(), s) == cfg_succs[bi].end()) {
                cfg_succs[bi].push_back(s);
            }
        };
        if (term.kind == InstKind::Br) {
            add_s(term.br_true_bb);
            if (term.br_is_cond) add_s(term.br_false_bb);
        } else if (term.kind == InstKind::Switch) {
            add_s(term.br_false_bb);
            for (const auto &sc : term.sw_cases) add_s(sc.bb_idx);
        }
    }
    std::vector<uint8_t> reach(nbb, 0);
    std::vector<uint32_t> bfs;
    if (nbb > 0) { reach[0] = 1; bfs.push_back(0); }
    for (size_t qi = 0; qi < bfs.size(); ++qi) {
        for (uint32_t s : cfg_succs[bfs[qi]]) {
            if (!reach[s]) { reach[s] = 1; bfs.push_back(s); }
        }
    }
    std::vector<uint32_t> indeg(nbb, 0);
    for (uint32_t u : bfs) {
        for (uint32_t v : cfg_succs[u]) ++indeg[v];
    }
    std::vector<uint32_t> topo;
    topo.reserve(bfs.size());
    std::vector<uint32_t> q;
    for (uint32_t u : bfs) {
        if (indeg[u] == 0) q.push_back(u);
    }
    for (size_t qi = 0; qi < q.size(); ++qi) {
        uint32_t u = q[qi];
        topo.push_back(u);
        for (uint32_t v : cfg_succs[u]) {
            if (--indeg[v] == 0) q.push_back(v);
        }
    }
    const bool is_dag = (topo.size() == bfs.size());
    cur_fn_is_dag_ = is_dag;
    cur_fn_live_bbs_ = static_cast<uint32_t>(bfs.size());
    std::vector<uint8_t> live_bb(nbb, 0);
    std::vector<uint8_t> bb_is_dynamic(nbb, 0);
    if (nbb > 0) {
        live_bb[0] = 1;
        bb_is_dynamic[0] = (dynamic_cf_depth_ > 0) ? 1u : 0u;
    }

    static const bool s_structured_cfg = []() {
        const char *e = std::getenv("NM_AIR_STRUCTURED_CFG");
        return !e || !e[0] || e[0] != '0';
    }();

    auto emit_block_body = [&](uint32_t bi,
                               bool dag_mode,
                               bool irr_loop_mode,
                               std::unordered_map<uint32_t, AirVal> &bb_vals,
                               bool &has_term,
                               const AirInst *&term_out) -> bool {
        // Start block local value map from root args + hoisted allocas + ONLY live spills/PHIs for `bi`.
        bb_vals = vals;
        if (dag_mode) {
            // At top-level DAG (outside all loops), all predecessors of `bi` have already been emitted,
            // so any constant PHI defined in `bi` is permanently invariant across all dominated loops!
            for (const auto &inst : fn.blocks[bi].insts) {
                if (inst.kind != InstKind::Phi) break;
                auto pit = phi_const_state.find(inst.value_id);
                if (pit != phi_const_state.end() && pit->second.has_val && !pit->second.dynamic) {
                    finalized_const_phis[inst.value_id] = ConstScalar{pit->second.val, pit->second.bit_size};
                }
            }
        }
        for (uint32_t vid : bb_needed_phis[bi]) {
            if (dag_mode) {
                auto pit = phi_const_state.find(vid);
                if (pit != phi_const_state.end() && pit->second.has_val && !pit->second.dynamic) {
                    AirVal av;
                    av.type_id = phi_slots[vid].type_id;
                    av.ssa = (pit->second.bit_size == 1)
                                 ? nir_imm_bool(&b_, (pit->second.val & 1u) != 0)
                                 : nir_imm_intN_t(&b_, pit->second.val, pit->second.bit_size);
                    bb_vals[vid] = std::move(av);
                    continue;
                }
            } else if (!irr_loop_mode) {
                auto fit = finalized_const_phis.find(vid);
                if (fit != finalized_const_phis.end()) {
                    AirVal av;
                    av.type_id = phi_slots[vid].type_id;
                    av.ssa = (fit->second.bit_size == 1)
                                 ? nir_imm_bool(&b_, (fit->second.val & 1u) != 0)
                                 : nir_imm_intN_t(&b_, fit->second.val, fit->second.bit_size);
                    bb_vals[vid] = std::move(av);
                    continue;
                }
            }
            AirVal av;
            if (load_from_slot(vid, phi_slots[vid], av)) bb_vals[vid] = std::move(av);
        }
        for (uint32_t vid : bb_needed_spills[bi]) {
            if (!irr_loop_mode) {
                auto xit = xbb_const_scalar.find(vid);
                if (xit != xbb_const_scalar.end()) {
                    AirVal av;
                    av.type_id = cross_bb_spills[vid].type_id;
                    av.ssa = (xit->second.bit_size == 1)
                                 ? nir_imm_bool(&b_, (xit->second.val & 1u) != 0)
                                 : nir_imm_intN_t(&b_, xit->second.val, xit->second.bit_size);
                    bb_vals[vid] = std::move(av);
                    continue;
                }
            }
            AirVal av;
            if (load_from_slot(vid, cross_bb_spills[vid], av)) bb_vals[vid] = std::move(av);
        }

        has_term = false;
        term_out = nullptr;
        for (const auto &inst : fn.blocks[bi].insts) {
            if (inst.kind == InstKind::Phi) continue;
            if (bi == 0 && hoisted_allocas.count(inst.value_id)) continue;

            if (inst.kind == InstKind::Ret ||
                inst.kind == InstKind::Unreachable ||
                inst.kind == InstKind::Br ||
                inst.kind == InstKind::Switch) {
                has_term = true;
                term_out = &inst;
                break;
            }

            if (!lower_non_term_inst(fn, inst, bb_vals)) return false;

            // Spill cross-BB definitions immediately after computing them.
            if (inst.value_id != 0) {
                if (auto sit = cross_bb_spills.find(inst.value_id); sit != cross_bb_spills.end()) {
                    const AirVal &dv = bb_vals[inst.value_id];
                    if (!store_to_slot(inst.value_id, sit->second, dv)) return false;
                    if (!irr_loop_mode && !sit->second.is_ptr_offset && !sit->second.is_agg && sit->second.var &&
                        dv.ssa && dv.ssa->num_components == 1) {
                        uint64_t cv = 0;
                        if (eval_const_u64(dv.ssa, cv)) {
                            xbb_const_scalar[inst.value_id] = ConstScalar{cv, dv.ssa->bit_size};
                        } else {
                            xbb_const_scalar.erase(inst.value_id);
                        }
                    } else {
                        xbb_const_scalar.erase(inst.value_id);
                    }
                }
            }
        }
        return true;
    };

    // Unified block emitter (PC-dispatch fallback & irreducible loops):
    //  - dag_mode == true: acyclic top-level DAG with constant propagation across blocks
    //  - loop_hdr != UINT32_MAX: structured natural loop L(loop_hdr) with members *loop_members
    //    (backedge -> loop_hdr falls through; exit outside *loop_members emits break!)
    //  - irr_loop_mode == true: localized irreducible PC-dispatch nir_loop (exit breaks loop)
    auto emit_block = [&](uint32_t bi,
                          bool dag_mode,
                          uint32_t loop_hdr,
                          const std::unordered_set<uint32_t> *loop_members,
                          bool irr_loop_mode) -> bool {
        std::unordered_map<uint32_t, AirVal> bb_vals;
        bool has_term = false;
        const AirInst *term_ptr = nullptr;
        if (!emit_block_body(bi, dag_mode, irr_loop_mode, bb_vals, has_term, term_ptr)) {
            return false;
        }

        auto emit_exit = [&]() {
            nir_store_var(&b_, pc_var, nir_imm_int(&b_, static_cast<int>(nbb)), 1);
            if (loop_hdr != UINT32_MAX || irr_loop_mode) {
                nir_jump(&b_, nir_jump_break);
            }
        };
        auto emit_edge_transition = [&](uint32_t target, bool track_const) -> bool {
            if (!emit_edge_copies(bi, target, bb_vals, track_const)) return false;
            nir_store_var(&b_, pc_var, nir_imm_int(&b_, static_cast<int>(target)), 1);
            if ((loop_hdr != UINT32_MAX || irr_loop_mode) && loop_members && !loop_members->count(target)) {
                nir_jump(&b_, nir_jump_break);
            }
            return true;
        };

        if (!has_term || !term_ptr) {
            emit_exit();
            return true;
        }
        const AirInst &inst = *term_ptr;
        if (inst.kind == InstKind::Ret) {
            if (!inst.operands.empty()) {
                AirVal rv = get_val(fn, bb_vals, inst.operands[0]);
                if (has_ret_slot) {
                    if (!store_to_slot(kRetSlotVid, ret_slot, rv)) return false;
                } else {
                    out_ret = std::move(rv);
                }
            }
            emit_exit();
            return true;
        }
        if (inst.kind == InstKind::Unreachable) {
            emit_exit();
            return true;
        }
        if (inst.kind == InstKind::Br) {
            if (!inst.br_is_cond) {
                if (inst.br_true_bb < nbb) {
                    live_bb[inst.br_true_bb] = 1;
                    if (bb_is_dynamic[bi]) bb_is_dynamic[inst.br_true_bb] = 1;
                }
                return emit_edge_transition(inst.br_true_bb, dag_mode);
            }
            AirVal cond = get_val(fn, bb_vals, inst.br_cond_val);
            nir_def *c1 = cond.ssa ? cond.ssa : nir_imm_false(&b_);
            bool const_cond = false;
            bool have_const_cond = eval_const_bool(c1, const_cond);
            if (!have_const_cond && sccp_converged) {
                const SccpVal scv = get_sccp_val(inst.br_cond_val);
                if (scv.kind == SccpKind::Const) {
                    const_cond = (scv.val & 1u) != 0;
                    have_const_cond = true;
                }
            }
            if (have_const_cond) {
                const uint32_t target = const_cond ? inst.br_true_bb : inst.br_false_bb;
                if (target < nbb) {
                    live_bb[target] = 1;
                    if (bb_is_dynamic[bi]) bb_is_dynamic[target] = 1;
                }
                return emit_edge_transition(target, dag_mode);
            }
            if (inst.br_true_bb < nbb) {
                live_bb[inst.br_true_bb] = 1;
                bb_is_dynamic[inst.br_true_bb] = 1;
            }
            if (inst.br_false_bb < nbb) {
                live_bb[inst.br_false_bb] = 1;
                bb_is_dynamic[inst.br_false_bb] = 1;
            }
            nir_if *bif = nir_push_if(&b_, c1);
            bool ok = emit_edge_transition(inst.br_true_bb, dag_mode);
            nir_push_else(&b_, bif);
            if (ok) ok = emit_edge_transition(inst.br_false_bb, dag_mode);
            nir_pop_if(&b_, bif);
            return ok;
        }
        if (inst.kind == InstKind::Switch) {
            AirVal sv = get_val(fn, bb_vals, inst.operands[0]);
            nir_def *sval = sv.ssa ? sv.ssa : nir_imm_int(&b_, 0);
            uint64_t const_sv = 0;
            bool have_const_sv = eval_const_u64(sval, const_sv);
            if (!have_const_sv && sccp_converged && !inst.operands.empty()) {
                const SccpVal ssv = get_sccp_val(inst.operands[0]);
                if (ssv.kind == SccpKind::Const) {
                    const_sv = ssv.val;
                    have_const_sv = true;
                }
            }
            if (have_const_sv) {
                uint32_t target = inst.br_false_bb;
                const uint64_t sm = mask_for_bits(sval->bit_size);
                for (const auto &sc : inst.sw_cases) {
                    if ((sc.val & sm) == (const_sv & sm)) {
                        target = sc.bb_idx;
                        break;
                    }
                }
                if (target < nbb) {
                    live_bb[target] = 1;
                    if (bb_is_dynamic[bi]) bb_is_dynamic[target] = 1;
                }
                return emit_edge_transition(target, dag_mode);
            }
            std::vector<nir_if *> sw_ifs;
            bool ok = true;
            for (const auto &sc : inst.sw_cases) {
                if (sc.bb_idx < nbb) {
                    live_bb[sc.bb_idx] = 1;
                    bb_is_dynamic[sc.bb_idx] = 1;
                }
                nir_if *sif = nir_push_if(&b_, nir_ieq_imm(&b_, sval, static_cast<int64_t>(sc.val)));
                sw_ifs.push_back(sif);
                if (ok) ok = emit_edge_transition(sc.bb_idx, dag_mode);
                nir_push_else(&b_, sif);
            }
            if (inst.br_false_bb < nbb) {
                live_bb[inst.br_false_bb] = 1;
                bb_is_dynamic[inst.br_false_bb] = 1;
            }
            if (ok) ok = emit_edge_transition(inst.br_false_bb, dag_mode);
            for (auto it = sw_ifs.rbegin(); it != sw_ifs.rend(); ++it) {
                nir_pop_if(&b_, *it);
            }
            return ok;
        }
        return true;
    };

    struct SuperNode {
        uint32_t entry = 0;
        bool is_loop = false;
    };

    // Structured IPDOM-guided CFG emitter for acyclic DAGs and reducible loop bodies.
    // Eliminates synthetic `cfg_pc` state-machine variables on structured branches, early exits,
    // and single-exit loops, while safely falling back to local `emit_block` only on non-tree regions.
    auto emit_structured_dag = [&](const std::unordered_set<uint32_t> &region_set,
                                   uint32_t loop_hdr,
                                   uint32_t region_entry,
                                   const std::vector<SuperNode> &snodes,
                                   const std::unordered_map<uint32_t, uint32_t> &bb_to_sn,
                                   const std::vector<uint32_t> &sn_topo,
                                   const std::map<uint32_t, std::unordered_set<uint32_t>> *nat_loops_ptr,
                                   const std::function<bool(uint32_t, bool &)> &emit_child_loop,
                                   bool &out_all_exits_jumped) -> bool {
        const uint32_t nsn = static_cast<uint32_t>(snodes.size());
        const uint32_t EXIT = nsn;
        const bool top_level_dag = (loop_hdr == UINT32_MAX);
        const std::unordered_set<uint32_t> *loop_members_ptr = top_level_dag ? nullptr : &region_set;

        std::vector<std::vector<uint32_t>> g_succs(nsn);
        std::vector<std::vector<uint32_t>> g_preds(nsn + 1u);
        std::vector<std::set<uint32_t>> loop_exit_bbs(nsn);

        auto add_edge = [&](uint32_t u, uint32_t v) {
            if (std::find(g_succs[u].begin(), g_succs[u].end(), v) == g_succs[u].end()) {
                g_succs[u].push_back(v);
                g_preds[v].push_back(u);
            }
        };

        for (uint32_t u = 0; u < nsn; ++u) {
            const SuperNode &sn = snodes[u];
            if (!sn.is_loop) {
                const uint32_t bi = sn.entry;
                if (fn.blocks[bi].insts.empty()) {
                    add_edge(u, EXIT);
                } else {
                    const auto &term = fn.blocks[bi].insts.back();
                    if (term.kind != InstKind::Br && term.kind != InstKind::Switch) {
                        add_edge(u, EXIT);
                    } else {
                        if (cfg_succs[bi].empty()) add_edge(u, EXIT);
                        for (uint32_t v : cfg_succs[bi]) {
                            if (region_set.count(v) && (top_level_dag || v != loop_hdr)) {
                                add_edge(u, bb_to_sn.at(v));
                            } else {
                                add_edge(u, EXIT);
                            }
                        }
                    }
                }
            } else {
                const uint32_t ch = sn.entry;
                const auto &cbody = nat_loops_ptr->at(ch);
                for (uint32_t x : cbody) {
                    if (fn.blocks[x].insts.empty()) {
                        loop_exit_bbs[u].insert(nbb);
                        add_edge(u, EXIT);
                        continue;
                    }
                    const auto &term = fn.blocks[x].insts.back();
                    if (term.kind != InstKind::Br && term.kind != InstKind::Switch) {
                        loop_exit_bbs[u].insert(nbb);
                        add_edge(u, EXIT);
                    }
                    for (uint32_t v : cfg_succs[x]) {
                        if (cbody.count(v)) continue;
                        loop_exit_bbs[u].insert(v);
                        if (region_set.count(v) && (top_level_dag || v != loop_hdr)) {
                            add_edge(u, bb_to_sn.at(v));
                        } else {
                            add_edge(u, EXIT);
                        }
                    }
                }
                if (g_succs[u].empty()) {
                    add_edge(u, EXIT);
                }
            }
        }

        // Immediate Post-Dominator over DAG nodes {0..nsn-1, EXIT}.
        std::vector<uint32_t> topo_pos(nsn + 1u, nsn);
        for (uint32_t i = 0; i < nsn; ++i) {
            topo_pos[sn_topo[i]] = i;
        }
        const size_t pw = (static_cast<size_t>(nsn) + 1u + 63u) / 64u;
        std::vector<std::vector<uint64_t>> pdom(nsn + 1u, std::vector<uint64_t>(pw, 0u));
        pdom[EXIT][EXIT >> 6] |= (uint64_t(1) << (EXIT & 63u));
        for (size_t ri = sn_topo.size(); ri > 0u; --ri) {
            const uint32_t u = sn_topo[ri - 1u];
            std::vector<uint64_t> acc(pw, ~uint64_t(0));
            for (uint32_t v : g_succs[u]) {
                for (size_t w = 0; w < pw; ++w) acc[w] &= pdom[v][w];
            }
            acc[u >> 6] |= (uint64_t(1) << (u & 63u));
            pdom[u] = std::move(acc);
        }
        std::vector<uint32_t> ipdom(nsn, EXIT);
        for (uint32_t u = 0; u < nsn; ++u) {
            uint32_t best = EXIT;
            uint32_t best_pos = nsn;
            for (uint32_t cand = 0; cand < nsn; ++cand) {
                if (cand == u) continue;
                if (((pdom[u][cand >> 6] >> (cand & 63u)) & 1u) != 0u) {
                    if (topo_pos[cand] < best_pos) {
                        best = cand;
                        best_pos = topo_pos[cand];
                    }
                }
            }
            ipdom[u] = best;
        }

        // Determine whether all exits leaving the enclosing loop are guaranteed to emit nir_jump_break
        // directly (eliminating trailing `if (pc_var != loop_hdr) break;` and backedge `pc_var` stores).
        bool all_exits_jumped = !top_level_dag;
        if (!top_level_dag) {
            for (uint32_t u = 0; u < nsn; ++u) {
                if (!snodes[u].is_loop) continue;
                if (loop_exit_bbs[u].size() > 1u) {
                    for (uint32_t eb : loop_exit_bbs[u]) {
                        if (eb >= nbb || !region_set.count(eb) || eb == loop_hdr) {
                            all_exits_jumped = false;
                            break;
                        }
                    }
                }
                if (!all_exits_jumped) break;
            }
        }
        out_all_exits_jumped = all_exits_jumped;

        auto collect_region_until = [&](const std::vector<uint32_t> &starts,
                                        uint32_t stop_sn) -> std::unordered_set<uint32_t> {
            std::unordered_set<uint32_t> vis;
            std::vector<uint32_t> stack;
            for (uint32_t s : starts) {
                if (s != stop_sn && s != EXIT && vis.insert(s).second) {
                    stack.push_back(s);
                }
            }
            while (!stack.empty()) {
                const uint32_t u = stack.back();
                stack.pop_back();
                for (uint32_t v : g_succs[u]) {
                    if (v != stop_sn && v != EXIT && vis.insert(v).second) {
                        stack.push_back(v);
                    }
                }
            }
            return vis;
        };

        std::vector<uint8_t> emitted_sn(nsn, 0);

        auto emit_flat_subset = [&](const std::unordered_set<uint32_t> &sub) -> bool {
            if (sub.empty()) return true;
            if (top_level_dag) ++dynamic_cf_depth_;
            bool ok = true;
            for (uint32_t sni : sn_topo) {
                if (!sub.count(sni) || emitted_sn[sni]) continue;
                const SuperNode &sn = snodes[sni];
                if (!live_bb[sn.entry]) continue;
                emitted_sn[sni] = 1;
                if (!sn.is_loop) {
                    nir_if *nif = nir_push_if(
                        &b_, nir_ieq_imm(&b_, nir_load_var(&b_, pc_var), static_cast<int>(sn.entry)));
                    ok = emit_block(sn.entry, top_level_dag, loop_hdr, loop_members_ptr, false);
                    nir_pop_if(&b_, nif);
                } else {
                    const uint32_t ch = sn.entry;
                    nir_if *guard_if = nir_push_if(
                        &b_, nir_ieq_imm(&b_, nir_load_var(&b_, pc_var), static_cast<int>(ch)));
                    bool child_all_exits_jumped = false;
                    nir_loop *cloop = nir_push_loop(&b_);
                    ok = emit_child_loop(ch, child_all_exits_jumped);
                    if (ok && !child_all_exits_jumped &&
                        !nir_block_ends_in_jump(nir_cursor_current_block(b_.cursor))) {
                        nir_if *ex_if = nir_push_if(
                            &b_, nir_ine_imm(&b_, nir_load_var(&b_, pc_var), static_cast<int>(ch)));
                        nir_jump(&b_, nir_jump_break);
                        nir_pop_if(&b_, ex_if);
                    }
                    nir_pop_loop(&b_, cloop);
                    if (ok) {
                        for (uint32_t eb : loop_exit_bbs[sni]) {
                            if (eb < nbb && region_set.count(eb)) live_bb[eb] = 1;
                        }
                        if (loop_exit_bbs[sni].size() == 1u) {
                            const uint32_t only_eb = *loop_exit_bbs[sni].begin();
                            if (!top_level_dag &&
                                (only_eb >= nbb || !region_set.count(only_eb))) {
                                nir_jump(&b_, nir_jump_break);
                            }
                        }
                    }
                    nir_pop_if(&b_, guard_if);
                }
                if (!ok) break;
            }
            if (top_level_dag) --dynamic_cf_depth_;
            return ok;
        };

        auto resolve_sn = [&](uint32_t target_bb) -> uint32_t {
            if (target_bb >= nbb || !region_set.count(target_bb) ||
                (!top_level_dag && target_bb == loop_hdr)) {
                return EXIT;
            }
            return bb_to_sn.at(target_bb);
        };

        std::function<bool(uint32_t, uint32_t)> emit_range = [&](uint32_t start_sn, uint32_t stop_sn) -> bool {
            uint32_t cur = start_sn;
            while (cur != stop_sn && cur != EXIT) {
                if (emitted_sn[cur]) break;
                emitted_sn[cur] = 1;
                const SuperNode &sn = snodes[cur];

                if (sn.is_loop) {
                    const uint32_t ch = sn.entry;
                    bool child_all_exits_jumped = false;
                    nir_loop *cloop = nir_push_loop(&b_);
                    const bool lok = emit_child_loop(ch, child_all_exits_jumped);
                    if (lok && !child_all_exits_jumped &&
                        !nir_block_ends_in_jump(nir_cursor_current_block(b_.cursor))) {
                        nir_if *ex_if = nir_push_if(
                            &b_, nir_ine_imm(&b_, nir_load_var(&b_, pc_var), static_cast<int>(ch)));
                        nir_jump(&b_, nir_jump_break);
                        nir_pop_if(&b_, ex_if);
                    }
                    nir_pop_loop(&b_, cloop);
                    if (!lok) return false;

                    if (loop_exit_bbs[cur].size() == 1u) {
                        const uint32_t only_bb = *loop_exit_bbs[cur].begin();
                        if (only_bb >= nbb) {
                            nir_store_var(&b_, pc_var, nir_imm_int(&b_, static_cast<int>(nbb)), 1);
                            if (!top_level_dag) nir_jump(&b_, nir_jump_break);
                            cur = EXIT;
                            break;
                        }
                        live_bb[only_bb] = 1;
                        if (!top_level_dag && !region_set.count(only_bb)) {
                            nir_store_var(&b_, pc_var, nir_imm_int(&b_, static_cast<int>(only_bb)), 1);
                            nir_jump(&b_, nir_jump_break);
                            cur = EXIT;
                            break;
                        }
                        if (!top_level_dag && only_bb == loop_hdr) {
                            if (!all_exits_jumped) {
                                nir_store_var(&b_, pc_var, nir_imm_int(&b_, static_cast<int>(loop_hdr)), 1);
                            }
                            cur = EXIT;
                            break;
                        }
                        cur = bb_to_sn.at(only_bb);
                        continue;
                    }
                    if (loop_exit_bbs[cur].empty()) {
                        cur = EXIT;
                        break;
                    }
                    // Multi-exit child loop: dispatch remaining post-loop subgraph via pc_var up to ipdom[cur].
                    for (uint32_t eb : loop_exit_bbs[cur]) {
                        if (eb < nbb && region_set.count(eb)) live_bb[eb] = 1;
                    }
                    const uint32_t M = ipdom[cur];
                    std::unordered_set<uint32_t> sub = collect_region_until(g_succs[cur], M);
                    if (!emit_flat_subset(sub)) return false;
                    if (M != EXIT && M != stop_sn) live_bb[snodes[M].entry] = 1;
                    cur = M;
                    continue;
                }

                // Basic block supernode
                const uint32_t bi = sn.entry;
                std::unordered_map<uint32_t, AirVal> bb_vals;
                bool has_term = false;
                const AirInst *term_ptr = nullptr;
                if (!emit_block_body(bi, top_level_dag, false, bb_vals, has_term, term_ptr)) {
                    return false;
                }

                auto handle_exit = [&]() {
                    nir_store_var(&b_, pc_var, nir_imm_int(&b_, static_cast<int>(nbb)), 1);
                    if (!top_level_dag) nir_jump(&b_, nir_jump_break);
                };

                if (!has_term || !term_ptr) {
                    handle_exit();
                    cur = EXIT;
                    break;
                }

                const AirInst &inst = *term_ptr;
                if (inst.kind == InstKind::Ret) {
                    if (!inst.operands.empty()) {
                        AirVal rv = get_val(fn, bb_vals, inst.operands[0]);
                        if (has_ret_slot) {
                            if (!store_to_slot(kRetSlotVid, ret_slot, rv)) return false;
                        } else {
                            out_ret = std::move(rv);
                        }
                    }
                    handle_exit();
                    cur = EXIT;
                    break;
                }
                if (inst.kind == InstKind::Unreachable) {
                    handle_exit();
                    cur = EXIT;
                    break;
                }

                auto emit_branch_edge_in_structured = [&](uint32_t target_bb, uint32_t merge_sn) -> bool {
                    if (target_bb >= nbb) {
                        handle_exit();
                        return true;
                    }
                    if (!emit_edge_copies(bi, target_bb, bb_vals, top_level_dag)) return false;
                    live_bb[target_bb] = 1;
                    if (!top_level_dag && !region_set.count(target_bb)) {
                        nir_store_var(&b_, pc_var, nir_imm_int(&b_, static_cast<int>(target_bb)), 1);
                        nir_jump(&b_, nir_jump_break);
                        return true;
                    }
                    if (!top_level_dag && target_bb == loop_hdr) {
                        if (!all_exits_jumped) {
                            nir_store_var(&b_, pc_var, nir_imm_int(&b_, static_cast<int>(loop_hdr)), 1);
                        }
                        return true;
                    }
                    const uint32_t t_sn = bb_to_sn.at(target_bb);
                    if (t_sn != merge_sn && t_sn != EXIT) {
                        if (bb_is_dynamic[bi]) bb_is_dynamic[target_bb] = 1;
                        return emit_range(t_sn, merge_sn);
                    }
                    return true;
                };

                // Detect single-target transition (unconditional Br, const-folded Br, const-folded Switch, or same-BB Br).
                bool is_single_target = false;
                uint32_t single_target_bb = nbb;
                nir_def *dyn_cond = nullptr;
                nir_def *dyn_sval = nullptr;

                if (inst.kind == InstKind::Br) {
                    if (!inst.br_is_cond) {
                        is_single_target = true;
                        single_target_bb = inst.br_true_bb;
                    } else {
                        AirVal cond = get_val(fn, bb_vals, inst.br_cond_val);
                        nir_def *c1 = cond.ssa ? cond.ssa : nir_imm_false(&b_);
                        bool const_cond = false;
                        bool have_const_cond = eval_const_bool(c1, const_cond);
                        if (!have_const_cond && sccp_converged) {
                            const SccpVal scv = get_sccp_val(inst.br_cond_val);
                            if (scv.kind == SccpKind::Const) {
                                const_cond = (scv.val & 1u) != 0;
                                have_const_cond = true;
                            }
                        }
                        if (have_const_cond) {
                            is_single_target = true;
                            single_target_bb = const_cond ? inst.br_true_bb : inst.br_false_bb;
                        } else if (inst.br_true_bb == inst.br_false_bb) {
                            is_single_target = true;
                            single_target_bb = inst.br_true_bb;
                        } else {
                            dyn_cond = c1;
                        }
                    }
                } else if (inst.kind == InstKind::Switch) {
                    AirVal sv = get_val(fn, bb_vals, inst.operands[0]);
                    nir_def *sval = sv.ssa ? sv.ssa : nir_imm_int(&b_, 0);
                    uint64_t const_sv = 0;
                    bool have_const_sv = eval_const_u64(sval, const_sv);
                    if (!have_const_sv && sccp_converged && !inst.operands.empty()) {
                        const SccpVal ssv = get_sccp_val(inst.operands[0]);
                        if (ssv.kind == SccpKind::Const) {
                            const_sv = ssv.val;
                            have_const_sv = true;
                        }
                    }
                    if (have_const_sv) {
                        is_single_target = true;
                        single_target_bb = inst.br_false_bb;
                        const uint64_t sm = mask_for_bits(sval->bit_size);
                        for (const auto &sc : inst.sw_cases) {
                            if ((sc.val & sm) == (const_sv & sm)) {
                                single_target_bb = sc.bb_idx;
                                break;
                            }
                        }
                    } else {
                        dyn_sval = sval;
                    }
                }

                if (is_single_target) {
                    if (single_target_bb >= nbb) {
                        handle_exit();
                        cur = EXIT;
                        break;
                    }
                    if (!emit_edge_copies(bi, single_target_bb, bb_vals, top_level_dag)) return false;
                    live_bb[single_target_bb] = 1;
                    if (!top_level_dag && !region_set.count(single_target_bb)) {
                        nir_store_var(&b_, pc_var, nir_imm_int(&b_, static_cast<int>(single_target_bb)), 1);
                        nir_jump(&b_, nir_jump_break);
                        cur = EXIT;
                        break;
                    }
                    if (!top_level_dag && single_target_bb == loop_hdr) {
                        if (!all_exits_jumped) {
                            nir_store_var(&b_, pc_var, nir_imm_int(&b_, static_cast<int>(loop_hdr)), 1);
                        }
                        cur = EXIT;
                        break;
                    }
                    if (bb_is_dynamic[bi]) bb_is_dynamic[single_target_bb] = 1;
                    cur = bb_to_sn.at(single_target_bb);
                    continue;
                }

                const uint32_t M = ipdom[cur];

                if (inst.kind == InstKind::Br && dyn_cond) {
                    const uint32_t t_bb = inst.br_true_bb;
                    const uint32_t f_bb = inst.br_false_bb;
                    const uint32_t t_sn = resolve_sn(t_bb);
                    const uint32_t f_sn = resolve_sn(f_bb);
                    const std::unordered_set<uint32_t> reach_t =
                        (t_sn != M && t_sn != EXIT) ? collect_region_until({t_sn}, M) : std::unordered_set<uint32_t>{};
                    const std::unordered_set<uint32_t> reach_f =
                        (f_sn != M && f_sn != EXIT) ? collect_region_until({f_sn}, M) : std::unordered_set<uint32_t>{};

                    bool can_structure = true;
                    for (uint32_t x : reach_t) {
                        if (emitted_sn[x] || reach_f.count(x)) {
                            can_structure = false;
                            break;
                        }
                        for (uint32_t p : g_preds[x]) {
                            if (p != cur && !reach_t.count(p)) {
                                can_structure = false;
                                break;
                            }
                        }
                        if (!can_structure) break;
                    }
                    if (can_structure) {
                        for (uint32_t x : reach_f) {
                            if (emitted_sn[x]) {
                                can_structure = false;
                                break;
                            }
                            for (uint32_t p : g_preds[x]) {
                                if (p != cur && !reach_f.count(p)) {
                                    can_structure = false;
                                    break;
                                }
                            }
                            if (!can_structure) break;
                        }
                    }

                    if (can_structure) {
                        if (t_bb < nbb) bb_is_dynamic[t_bb] = 1;
                        if (f_bb < nbb) bb_is_dynamic[f_bb] = 1;
                        nir_if *bif = nir_push_if(&b_, dyn_cond);
                        ++dynamic_cf_depth_;
                        bool ok = emit_branch_edge_in_structured(t_bb, M);
                        nir_push_else(&b_, bif);
                        if (ok) ok = emit_branch_edge_in_structured(f_bb, M);
                        nir_pop_if(&b_, bif);
                        --dynamic_cf_depth_;
                        if (!ok) return false;
                        if (M != EXIT && M != stop_sn) live_bb[snodes[M].entry] = 1;
                        cur = M;
                        continue;
                    }

                    // Local fallback for non-tree branch diamond
                    auto emit_edge_pc = [&](uint32_t target) -> bool {
                        if (!emit_edge_copies(bi, target, bb_vals, top_level_dag)) return false;
                        if (target < nbb) {
                            live_bb[target] = 1;
                            bb_is_dynamic[target] = 1;
                        }
                        nir_store_var(&b_, pc_var, nir_imm_int(&b_, static_cast<int>(target)), 1);
                        if (!top_level_dag && loop_members_ptr && !loop_members_ptr->count(target)) {
                            nir_jump(&b_, nir_jump_break);
                        }
                        return true;
                    };
                    nir_if *bif = nir_push_if(&b_, dyn_cond);
                    bool ok = emit_edge_pc(t_bb);
                    nir_push_else(&b_, bif);
                    if (ok) ok = emit_edge_pc(f_bb);
                    nir_pop_if(&b_, bif);
                    if (!ok) return false;
                    std::unordered_set<uint32_t> sub = reach_t;
                    sub.insert(reach_f.begin(), reach_f.end());
                    if (!emit_flat_subset(sub)) return false;
                    if (M != EXIT && M != stop_sn) live_bb[snodes[M].entry] = 1;
                    cur = M;
                    continue;
                }

                if (inst.kind == InstKind::Switch && dyn_sval) {
                    auto emit_edge_pc = [&](uint32_t target) -> bool {
                        if (!emit_edge_copies(bi, target, bb_vals, top_level_dag)) return false;
                        if (target < nbb) {
                            live_bb[target] = 1;
                            bb_is_dynamic[target] = 1;
                        }
                        nir_store_var(&b_, pc_var, nir_imm_int(&b_, static_cast<int>(target)), 1);
                        if (!top_level_dag && loop_members_ptr && !loop_members_ptr->count(target)) {
                            nir_jump(&b_, nir_jump_break);
                        }
                        return true;
                    };
                    std::vector<uint32_t> starts;
                    std::vector<nir_if *> sw_ifs;
                    bool ok = true;
                    for (const auto &sc : inst.sw_cases) {
                        const uint32_t s_sn = resolve_sn(sc.bb_idx);
                        if (s_sn != M && s_sn != EXIT) starts.push_back(s_sn);
                        nir_if *sif = nir_push_if(&b_, nir_ieq_imm(&b_, dyn_sval, static_cast<int64_t>(sc.val)));
                        sw_ifs.push_back(sif);
                        if (ok) ok = emit_edge_pc(sc.bb_idx);
                        nir_push_else(&b_, sif);
                    }
                    {
                        const uint32_t d_sn = resolve_sn(inst.br_false_bb);
                        if (d_sn != M && d_sn != EXIT) starts.push_back(d_sn);
                    }
                    if (ok) ok = emit_edge_pc(inst.br_false_bb);
                    for (auto it = sw_ifs.rbegin(); it != sw_ifs.rend(); ++it) {
                        nir_pop_if(&b_, *it);
                    }
                    if (!ok) return false;
                    std::unordered_set<uint32_t> sub = collect_region_until(starts, M);
                    if (!emit_flat_subset(sub)) return false;
                    if (M != EXIT && M != stop_sn) live_bb[snodes[M].entry] = 1;
                    cur = M;
                    continue;
                }

                cur = EXIT;
                break;
            }
            return true;
        };

        const uint32_t entry_sn = bb_to_sn.at(region_entry);
        live_bb[region_entry] = 1;
        return emit_range(entry_sn, EXIT);
    };

    if (is_dag) {
        if (s_structured_cfg && !topo.empty() && topo.size() <= 512u) {
            std::unordered_set<uint32_t> dag_set(bfs.begin(), bfs.end());
            std::vector<SuperNode> snodes;
            snodes.reserve(topo.size());
            std::unordered_map<uint32_t, uint32_t> bb_to_sn;
            bb_to_sn.reserve(topo.size());
            std::vector<uint32_t> sn_topo;
            sn_topo.reserve(topo.size());
            for (uint32_t i = 0; i < static_cast<uint32_t>(topo.size()); ++i) {
                const uint32_t bi = topo[i];
                snodes.push_back(SuperNode{bi, false});
                bb_to_sn[bi] = i;
                sn_topo.push_back(i);
            }
            bool dummy_exits = false;
            std::function<bool(uint32_t, bool &)> no_loop = [](uint32_t, bool &) { return false; };
            if (!emit_structured_dag(dag_set, UINT32_MAX, 0u, snodes, bb_to_sn, sn_topo, nullptr, no_loop, dummy_exits)) {
                return false;
            }
        } else {
            for (uint32_t bi : topo) {
                if (!live_bb[bi]) continue;
                const bool dyn = bb_is_dynamic[bi] != 0;
                if (dyn) ++dynamic_cf_depth_;
                bool ok = true;
                if (bi == 0) {
                    ok = emit_block(0, true, UINT32_MAX, nullptr, false);
                } else {
                    nir_if *nif = nir_push_if(&b_, nir_ieq_imm(&b_, nir_load_var(&b_, pc_var), static_cast<int>(bi)));
                    ok = emit_block(bi, true, UINT32_MAX, nullptr, false);
                    nir_pop_if(&b_, nif);
                }
                if (dyn) --dynamic_cf_depth_;
                if (!ok) return false;
            }
        }
    } else {
        // Cyclic CFG: compute dominators + natural loops over reachable blocks so reducible
        // loops emit as nested structured nir_loops with guaranteed lane reconvergence at every
        // loop exit before any post-loop barrier / implicit-LOD sam / derivative!
        const size_t M = bfs.size();
        std::vector<int32_t> bb_to_idx(nbb, -1);
        for (size_t i = 0; i < M; ++i) bb_to_idx[bfs[i]] = static_cast<int32_t>(i);
        std::vector<std::vector<uint32_t>> reach_preds(nbb);
        for (uint32_t u : bfs) {
            for (uint32_t v : cfg_succs[u]) {
                if (reach[v]) reach_preds[v].push_back(u);
            }
        }
        const size_t nwords = (M + 63u) / 64u;
        std::vector<std::vector<uint64_t>> dom(M, std::vector<uint64_t>(nwords, ~uint64_t(0)));
        const uint64_t last_mask = (M % 64u == 0u) ? ~uint64_t(0) : ((uint64_t(1) << (M % 64u)) - 1u);
        for (size_t i = 0; i < M; ++i) dom[i][nwords - 1] &= last_mask;
        std::fill(dom[0].begin(), dom[0].end(), 0u);
        dom[0][0] = 1u;

        bool dom_changed = true;
        while (dom_changed) {
            dom_changed = false;
            for (size_t i = 1; i < M; ++i) {
                const uint32_t v = bfs[i];
                if (reach_preds[v].empty()) continue;
                std::vector<uint64_t> nd(nwords, ~uint64_t(0));
                nd[nwords - 1] &= last_mask;
                for (uint32_t p : reach_preds[v]) {
                    const size_t pi = static_cast<size_t>(bb_to_idx[p]);
                    for (size_t w = 0; w < nwords; ++w) nd[w] &= dom[pi][w];
                }
                nd[i >> 6] |= (uint64_t(1) << (i & 63u));
                if (nd != dom[i]) {
                    dom[i] = std::move(nd);
                    dom_changed = true;
                }
            }
        }
        auto dominates = [&](uint32_t h, uint32_t u) -> bool {
            const int32_t hi = bb_to_idx[h];
            const int32_t ui = bb_to_idx[u];
            if (hi < 0 || ui < 0) return false;
            return ((dom[static_cast<size_t>(ui)][static_cast<size_t>(hi) >> 6] >> (static_cast<size_t>(hi) & 63u)) & 1u) != 0;
        };

        // Collect natural loops: for each backedge u -> h (h dominates u), reverse-BFS from u to h.
        std::map<uint32_t, std::unordered_set<uint32_t>> nat_loops;
        for (uint32_t u : bfs) {
            for (uint32_t h : cfg_succs[u]) {
                if (!reach[h] || !dominates(h, u)) continue;
                auto &body = nat_loops[h];
                body.insert(h);
                if (body.insert(u).second) {
                    std::vector<uint32_t> stack = {u};
                    while (!stack.empty()) {
                        uint32_t cur = stack.back();
                        stack.pop_back();
                        if (cur == h) continue;
                        for (uint32_t p : reach_preds[cur]) {
                            if (body.insert(p).second) stack.push_back(p);
                        }
                    }
                }
            }
        }

        // B1-P0.8: Transitive convergent-op detector (barriers, simd/quad subgroup ops, derivatives)
        // spanning direct calls, internal helpers, linked functions, and visible function tables.
        auto is_convergent_intrinsic_name = [](const std::string &name) -> bool {
            return name == "air.wg.barrier" ||
                   name == "air.simdgroup.barrier" ||
                   starts_with(name, "air.simd_") ||
                   starts_with(name, "air.simdgroup_") ||
                   starts_with(name, "air.quad_") ||
                   starts_with(name, "air.dfdx") ||
                   starts_with(name, "air.fast_dfdx") ||
                   starts_with(name, "air.dfdy") ||
                   starts_with(name, "air.fast_dfdy") ||
                   starts_with(name, "air.fwidth");
        };
        std::unordered_map<const AirFunction *, uint8_t> fn_conv_memo; // 1=visiting, 2=no, 3=yes
        std::unordered_set<const StitchGraphDef *> sg_conv_vis;
        std::function<bool(const AirModule *, const AirFunction *)> fn_has_convergent_op;
        std::function<bool(const StitchGraphDef *)> sg_has_convergent_op =
            [&](const StitchGraphDef *sg) -> bool {
            if (!sg || !sg_conv_vis.insert(sg).second) return false;
            for (const auto &nd : sg->nodes) {
                const AirModule *cm = nullptr;
                const AirFunction *cf = nullptr;
                const std::unordered_map<uint32_t, FuncConstBinding> *cfcs = nullptr;
                const StitchGraphDef *csub = nullptr;
                if (resolve_stitch_callee(*sg, nd.callee_name, cm, cf, cfcs, csub)) {
                    if (csub && sg_has_convergent_op(csub)) return true;
                    if (cm && cf && fn_has_convergent_op(cm, cf)) return true;
                }
            }
            return false;
        };
        auto inst_has_convergent_op = [&](const AirModule *m, const AirInst &inst) -> bool {
            if (inst.kind != InstKind::Call) return false;
            const AirFunction *callee = m->lookup_function(inst.callee_val_id);
            if (callee) {
                if (is_convergent_intrinsic_name(callee->name)) return true;
                if (!callee->is_declaration) {
                    return fn_has_convergent_op(m, callee);
                }
                const std::string stripped = strip_vis_suffix(callee->name);
                auto lit = opts_.linked_functions.find(callee->name);
                if (lit == opts_.linked_functions.end() && stripped != callee->name) {
                    lit = opts_.linked_functions.find(stripped);
                }
                if (lit != opts_.linked_functions.end()) {
                    if (lit->second.module) {
                        const AirFunction *lfn = lit->second.module->find_function_by_name(lit->second.entry_name);
                        return fn_has_convergent_op(lit->second.module.get(), lfn);
                    }
                    if (!lit->second.stitched_symbol.empty()) {
                        auto sgit = opts_.stitched_functions.find(lit->second.stitched_symbol);
                        if (sgit != opts_.stitched_functions.end()) return sg_has_convergent_op(&sgit->second);
                    }
                }
                if (auto sgit = opts_.stitched_functions.find(stripped); sgit != opts_.stitched_functions.end()) {
                    return sg_has_convergent_op(&sgit->second);
                }
                if (stripped != callee->name) {
                    const AirFunction *same = m->find_function_by_name(stripped);
                    if (same && !same->is_declaration) return fn_has_convergent_op(m, same);
                }
                return false;
            }
            // Indirect VFT call: conservatively scan bound visible function table targets
            for (const auto &[loc, tbl] : opts_.visible_function_tables) {
                (void)loc;
                for (const auto &ef : tbl) {
                    if (ef.module) {
                        const AirFunction *tf = ef.module->find_function_by_name(ef.entry_name);
                        if (fn_has_convergent_op(ef.module.get(), tf)) return true;
                    } else if (!ef.stitched_symbol.empty()) {
                        auto sgit = opts_.stitched_functions.find(ef.stitched_symbol);
                        if (sgit != opts_.stitched_functions.end() && sg_has_convergent_op(&sgit->second)) return true;
                    }
                }
            }
            return false;
        };
        fn_has_convergent_op = [&](const AirModule *m, const AirFunction *f) -> bool {
            if (!m || !f) return false;
            auto it = fn_conv_memo.find(f);
            if (it != fn_conv_memo.end()) return it->second == 3u;
            fn_conv_memo[f] = 1u;
            bool found = false;
            for (const auto &blk : f->blocks) {
                for (const auto &inst : blk.insts) {
                    if (inst_has_convergent_op(m, inst)) {
                        found = true;
                        break;
                    }
                }
                if (found) break;
            }
            fn_conv_memo[f] = found ? 3u : 2u;
            return found;
        };
        auto block_has_convergent_op = [&](uint32_t bi) -> bool {
            for (const auto &inst : fn.blocks[bi].insts) {
                if (inst_has_convergent_op(cur_mod_, inst)) return true;
            }
            return false;
        };

        auto is_subset = [](const std::unordered_set<uint32_t> &a,
                            const std::unordered_set<uint32_t> &b) -> bool {
            if (a.size() > b.size()) return false;
            for (uint32_t x : a) if (!b.count(x)) return false;
            return true;
        };
        auto is_disjoint = [](const std::unordered_set<uint32_t> &a,
                              const std::unordered_set<uint32_t> &b) -> bool {
            for (uint32_t x : a) if (b.count(x)) return false;
            return true;
        };

        std::function<bool(const std::unordered_set<uint32_t> &, uint32_t, uint32_t, bool &)> emit_region =
            [&](const std::unordered_set<uint32_t> &region_set,
                uint32_t loop_hdr,
                uint32_t region_entry,
                bool &out_all_exits_jumped) -> bool {
            out_all_exits_jumped = false;
            // 1. Identify child natural loops strictly inside region_set and check laminar nesting.
            bool irreducible = false;
            std::vector<uint32_t> child_hdrs;
            for (const auto &[ch, cbody] : nat_loops) {
                if (ch == loop_hdr) continue;
                if (!region_set.count(ch)) continue;
                if (!is_subset(cbody, region_set)) {
                    irreducible = true;
                    break;
                }
                child_hdrs.push_back(ch);
            }
            if (!irreducible) {
                for (size_t i = 0; i < child_hdrs.size() && !irreducible; ++i) {
                    for (size_t j = i + 1; j < child_hdrs.size(); ++j) {
                        const auto &a = nat_loops[child_hdrs[i]];
                        const auto &b = nat_loops[child_hdrs[j]];
                        if (!is_disjoint(a, b) && !is_subset(a, b) && !is_subset(b, a)) {
                            irreducible = true;
                            break;
                        }
                    }
                }
            }

            // Keep only maximal child loops within region_set.
            std::vector<uint32_t> max_child_hdrs;
            if (!irreducible) {
                for (uint32_t ch : child_hdrs) {
                    bool strictly_nested = false;
                    for (uint32_t oh : child_hdrs) {
                        if (oh == ch) continue;
                        const auto &a = nat_loops[ch];
                        const auto &b = nat_loops[oh];
                        if (a.size() < b.size() && is_subset(a, b)) {
                            strictly_nested = true;
                            break;
                        }
                    }
                    if (!strictly_nested) max_child_hdrs.push_back(ch);
                }
            }


            std::vector<SuperNode> snodes;
            std::unordered_map<uint32_t, uint32_t> bb_to_sn;

            if (!irreducible) {
                for (uint32_t ch : max_child_hdrs) {
                    const uint32_t sni = static_cast<uint32_t>(snodes.size());
                    snodes.push_back(SuperNode{ch, true});
                    for (uint32_t x : nat_loops[ch]) bb_to_sn[x] = sni;
                }
                std::vector<uint32_t> standalone;
                for (uint32_t bi : region_set) {
                    if (!bb_to_sn.count(bi)) standalone.push_back(bi);
                }
                std::sort(standalone.begin(), standalone.end());
                for (uint32_t bi : standalone) {
                    const uint32_t sni = static_cast<uint32_t>(snodes.size());
                    snodes.push_back(SuperNode{bi, false});
                    bb_to_sn[bi] = sni;
                }

                const size_t nsn = snodes.size();
                std::vector<std::vector<uint32_t>> sn_succs(nsn);
                std::vector<uint32_t> sn_indeg(nsn, 0);
                for (uint32_t u : region_set) {
                    const uint32_t su = bb_to_sn[u];
                    for (uint32_t v : cfg_succs[u]) {
                        if (!region_set.count(v)) continue;
                        if (loop_hdr != UINT32_MAX && v == loop_hdr) continue; // backedge of enclosing loop
                        const uint32_t sv = bb_to_sn[v];
                        if (su == sv) continue;
                        if (snodes[sv].is_loop && v != snodes[sv].entry) {
                            irreducible = true;
                            break;
                        }
                        if (std::find(sn_succs[su].begin(), sn_succs[su].end(), sv) == sn_succs[su].end()) {
                            sn_succs[su].push_back(sv);
                            ++sn_indeg[sv];
                        }
                    }
                    if (irreducible) break;
                }

                std::vector<uint32_t> sn_topo;
                if (!irreducible) {
                    sn_topo.reserve(nsn);
                    std::vector<uint32_t> sn_q;
                    auto entry_sn_it = bb_to_sn.find(region_entry);
                    if (entry_sn_it != bb_to_sn.end() && sn_indeg[entry_sn_it->second] == 0) {
                        sn_q.push_back(entry_sn_it->second);
                    }
                    for (uint32_t i = 0; i < nsn; ++i) {
                        if (sn_indeg[i] == 0 &&
                            (entry_sn_it == bb_to_sn.end() || i != entry_sn_it->second)) {
                            sn_q.push_back(i);
                        }
                    }
                    for (size_t qi = 0; qi < sn_q.size(); ++qi) {
                        const uint32_t u = sn_q[qi];
                        sn_topo.push_back(u);
                        for (uint32_t v : sn_succs[u]) {
                            if (--sn_indeg[v] == 0) sn_q.push_back(v);
                        }
                    }
                    if (sn_topo.size() != nsn) irreducible = true;
                }

                if (!irreducible) {
                    if (s_structured_cfg && nsn > 0u && nsn <= 512u) {
                        std::function<bool(uint32_t, bool &)> emit_child_cb =
                            [&](uint32_t ch, bool &child_exits) -> bool {
                            return emit_region(nat_loops[ch], ch, ch, child_exits);
                        };
                        return emit_structured_dag(region_set, loop_hdr, region_entry, snodes, bb_to_sn, sn_topo,
                                                   &nat_loops, emit_child_cb, out_all_exits_jumped);
                    }
                    // Fallback flat topological emitter for oversized (>512 supernode) regions or A830_AIR_STRUCTURED_CFG=0
                    const bool top_level_dag = (loop_hdr == UINT32_MAX);
                    live_bb[region_entry] = 1;
                    for (size_t idx = 0; idx < sn_topo.size(); ++idx) {
                        const SuperNode &sn = snodes[sn_topo[idx]];
                        if (!live_bb[sn.entry]) continue;
                        const bool uncond_first = (idx == 0 && sn.entry == region_entry);
                        if (!sn.is_loop) {
                            if (uncond_first) {
                                if (!emit_block(sn.entry, top_level_dag, loop_hdr,
                                                (loop_hdr != UINT32_MAX) ? &region_set : nullptr, false)) {
                                    return false;
                                }
                            } else {
                                nir_if *nif = nir_push_if(
                                    &b_, nir_ieq_imm(&b_, nir_load_var(&b_, pc_var), static_cast<int>(sn.entry)));
                                const bool ok = emit_block(sn.entry, top_level_dag, loop_hdr,
                                                           (loop_hdr != UINT32_MAX) ? &region_set : nullptr, false);
                                nir_pop_if(&b_, nif);
                                if (!ok) return false;
                            }
                        } else {
                            const uint32_t ch = sn.entry;
                            nir_if *guard_if = nullptr;
                            if (!uncond_first) {
                                guard_if = nir_push_if(
                                    &b_, nir_ieq_imm(&b_, nir_load_var(&b_, pc_var), static_cast<int>(ch)));
                            }
                            bool child_all_exits_jumped = false;
                            nir_loop *cloop = nir_push_loop(&b_);
                            const bool ok = emit_region(nat_loops[ch], ch, ch, child_all_exits_jumped);
                            if (ok && !child_all_exits_jumped &&
                                !nir_block_ends_in_jump(nir_cursor_current_block(b_.cursor))) {
                                nir_if *ex_if = nir_push_if(
                                    &b_, nir_ine_imm(&b_, nir_load_var(&b_, pc_var), static_cast<int>(ch)));
                                nir_jump(&b_, nir_jump_break);
                                nir_pop_if(&b_, ex_if);
                            }
                            nir_pop_loop(&b_, cloop);
                            if (guard_if) nir_pop_if(&b_, guard_if);
                            if (!ok) return false;
                        }
                    }
                    return true;
                }
            }

            // B1-P0.8: Irreducible region Tarjan SCC topological decomposition.
            // Singleton acyclic SCCs (including post-SCC tails!) emit OUTSIDE any pc_var loop so
            // lanes reconverge before post-SCC barriers/subgroups/derivatives; single-entry cyclic
            // SCCs recurse as nested structured loops; only multi-entry irreducible SCCs run in a
            // localized pc_var nir_loop (and reject convergent ops honestly under Contract 7).
            std::vector<uint32_t> reg_bbs(region_set.begin(), region_set.end());
            std::sort(reg_bbs.begin(), reg_bbs.end());
            const size_t rn = reg_bbs.size();
            std::unordered_map<uint32_t, uint32_t> reg_idx;
            reg_idx.reserve(rn);
            for (size_t i = 0; i < rn; ++i) reg_idx[reg_bbs[i]] = static_cast<uint32_t>(i);

            std::vector<std::vector<uint32_t>> reg_succs(rn);
            for (size_t i = 0; i < rn; ++i) {
                const uint32_t u = reg_bbs[i];
                for (uint32_t v : cfg_succs[u]) {
                    if (loop_hdr != UINT32_MAX && v == loop_hdr) continue;
                    auto vit = reg_idx.find(v);
                    if (vit != reg_idx.end()) reg_succs[i].push_back(vit->second);
                }
            }

            std::vector<int32_t> disc(rn, -1), low(rn, 0);
            std::vector<uint8_t> on_stack(rn, 0);
            std::vector<uint32_t> tstack;
            std::vector<std::vector<uint32_t>> sccs;
            std::vector<uint32_t> node_to_scc(rn, 0);
            int32_t timer = 0;
            std::function<void(uint32_t)> tarjan = [&](uint32_t u) {
                disc[u] = low[u] = timer++;
                tstack.push_back(u);
                on_stack[u] = 1;
                for (uint32_t v : reg_succs[u]) {
                    if (disc[v] < 0) {
                        tarjan(v);
                        low[u] = std::min(low[u], low[v]);
                    } else if (on_stack[v]) {
                        low[u] = std::min(low[u], disc[v]);
                    }
                }
                if (low[u] == disc[u]) {
                    const uint32_t sid = static_cast<uint32_t>(sccs.size());
                    std::vector<uint32_t> comp;
                    while (true) {
                        const uint32_t w = tstack.back();
                        tstack.pop_back();
                        on_stack[w] = 0;
                        node_to_scc[w] = sid;
                        comp.push_back(reg_bbs[w]);
                        if (w == u) break;
                    }
                    std::sort(comp.begin(), comp.end());
                    sccs.push_back(std::move(comp));
                }
            };
            if (auto eit = reg_idx.find(region_entry); eit != reg_idx.end()) {
                tarjan(eit->second);
            }
            for (uint32_t i = 0; i < rn; ++i) {
                if (disc[i] < 0) tarjan(i);
            }

            const size_t nscc = sccs.size();
            std::vector<std::vector<uint32_t>> scc_succs(nscc);
            std::vector<uint32_t> scc_indeg(nscc, 0);
            for (size_t i = 0; i < rn; ++i) {
                const uint32_t su = node_to_scc[i];
                for (uint32_t vi : reg_succs[i]) {
                    const uint32_t sv = node_to_scc[vi];
                    if (su == sv) continue;
                    if (std::find(scc_succs[su].begin(), scc_succs[su].end(), sv) == scc_succs[su].end()) {
                        scc_succs[su].push_back(sv);
                        ++scc_indeg[sv];
                    }
                }
            }
            std::vector<uint32_t> scc_topo;
            scc_topo.reserve(nscc);
            std::vector<uint32_t> scc_q;
            uint32_t entry_scc = UINT32_MAX;
            if (auto eit = reg_idx.find(region_entry); eit != reg_idx.end()) {
                entry_scc = node_to_scc[eit->second];
                if (scc_indeg[entry_scc] == 0) scc_q.push_back(entry_scc);
            }
            for (uint32_t i = 0; i < nscc; ++i) {
                if (scc_indeg[i] == 0 && i != entry_scc) scc_q.push_back(i);
            }
            for (size_t qi = 0; qi < scc_q.size(); ++qi) {
                const uint32_t su = scc_q[qi];
                scc_topo.push_back(su);
                for (uint32_t sv : scc_succs[su]) {
                    if (--scc_indeg[sv] == 0) scc_q.push_back(sv);
                }
            }

            for (size_t idx = 0; idx < scc_topo.size(); ++idx) {
                const auto &scc_bbs = sccs[scc_topo[idx]];
                bool is_cyclic = (scc_bbs.size() > 1u);
                if (!is_cyclic && scc_bbs.size() == 1u) {
                    const uint32_t ui = reg_idx[scc_bbs[0]];
                    for (uint32_t vi : reg_succs[ui]) {
                        if (vi == ui) { is_cyclic = true; break; }
                    }
                }

                if (!is_cyclic) {
                    const uint32_t u = scc_bbs[0];
                    const bool uncond_first = (idx == 0 && u == region_entry);
                    if (uncond_first) {
                        if (!emit_block(u, false, loop_hdr,
                                        (loop_hdr != UINT32_MAX) ? &region_set : nullptr, false)) {
                            return false;
                        }
                    } else {
                        nir_if *nif = nir_push_if(
                            &b_, nir_ieq_imm(&b_, nir_load_var(&b_, pc_var), static_cast<int>(u)));
                        const bool ok = emit_block(u, false, loop_hdr,
                                                   (loop_hdr != UINT32_MAX) ? &region_set : nullptr, false);
                        nir_pop_if(&b_, nif);
                        if (!ok) return false;
                    }
                    continue;
                }

                std::unordered_set<uint32_t> scc_set(scc_bbs.begin(), scc_bbs.end());
                std::vector<uint32_t> entries;
                for (uint32_t v : scc_bbs) {
                    bool is_entry_node = (v == region_entry);
                    if (!is_entry_node && !(loop_hdr != UINT32_MAX && v == loop_hdr)) {
                        for (uint32_t p : reach_preds[v]) {
                            if (region_set.count(p) && !scc_set.count(p)) {
                                is_entry_node = true;
                                break;
                            }
                        }
                    }
                    if (is_entry_node) entries.push_back(v);
                }

                // Single-entry cyclic SCC: peel as nested structured nir_loop & recurse!
                if (entries.size() == 1u &&
                    (scc_set.size() < region_set.size() || (loop_hdr == UINT32_MAX && entries[0] == region_entry))) {
                    const uint32_t eh = entries[0];
                    const bool uncond_first = (idx == 0 && eh == region_entry);
                    nir_if *guard_if = nullptr;
                    if (!uncond_first) {
                        guard_if = nir_push_if(
                            &b_, nir_ieq_imm(&b_, nir_load_var(&b_, pc_var), static_cast<int>(eh)));
                    }
                    bool child_all_exits_jumped = false;
                    nir_loop *cloop = nir_push_loop(&b_);
                    const bool ok = emit_region(scc_set, eh, eh, child_all_exits_jumped);
                    if (ok && !child_all_exits_jumped &&
                        !nir_block_ends_in_jump(nir_cursor_current_block(b_.cursor))) {
                        nir_if *ex_if = nir_push_if(
                            &b_, nir_ine_imm(&b_, nir_load_var(&b_, pc_var), static_cast<int>(eh)));
                        nir_jump(&b_, nir_jump_break);
                        nir_pop_if(&b_, ex_if);
                    }
                    nir_pop_loop(&b_, cloop);
                    if (guard_if) nir_pop_if(&b_, guard_if);
                    if (!ok) return false;
                    continue;
                }

                // Multi-entry irreducible SCC: reject convergent ops (barriers/subgroups/derivatives).
                for (uint32_t bi : scc_bbs) {
                    if (block_has_convergent_op(bi)) {
                        return fail(A830_AIR_ERR_UNSUPPORTED_OPCODE,
                                    "irreducible CFG SCC containing convergent op (barrier/subgroup/derivative) cannot guarantee reconvergent execution");
                    }
                }

                nir_if *guard_if = nullptr;
                if (!entries.empty() && !(idx == 0 && entries.size() == 1u && entries[0] == region_entry)) {
                    nir_def *epc = nir_load_var(&b_, pc_var);
                    nir_def *in_ent = nir_ieq_imm(&b_, epc, static_cast<int>(entries[0]));
                    for (size_t ei = 1; ei < entries.size(); ++ei) {
                        in_ent = nir_ior(&b_, in_ent, nir_ieq_imm(&b_, epc, static_cast<int>(entries[ei])));
                    }
                    guard_if = nir_push_if(&b_, in_ent);
                }

                nir_loop *iloop = nir_push_loop(&b_);
                nir_def *cur_pc = nir_load_var(&b_, pc_var);
                std::function<bool(size_t, size_t)> emit_irr = [&](size_t lo, size_t hi) -> bool {
                    if (lo >= hi) {
                        nir_jump(&b_, nir_jump_break);
                        return true;
                    }
                    if (lo + 1 == hi) {
                        const uint32_t bbi = scc_bbs[lo];
                        nir_if *eif = nir_push_if(&b_, nir_ieq_imm(&b_, cur_pc, static_cast<int>(bbi)));
                        const bool ok = emit_block(bbi, false, UINT32_MAX, &scc_set, true);
                        nir_push_else(&b_, eif);
                        nir_jump(&b_, nir_jump_break);
                        nir_pop_if(&b_, eif);
                        return ok;
                    }
                    const size_t mid = lo + (hi - lo) / 2u;
                    nir_if *nif = nir_push_if(&b_, nir_ult_imm(&b_, cur_pc, static_cast<int>(scc_bbs[mid])));
                    bool ok = emit_irr(lo, mid);
                    nir_push_else(&b_, nif);
                    if (ok) ok = emit_irr(mid, hi);
                    nir_pop_if(&b_, nif);
                    return ok;
                };
                const bool irr_ok = emit_irr(0u, scc_bbs.size());
                nir_pop_loop(&b_, iloop);
                if (guard_if) nir_pop_if(&b_, guard_if);
                if (!irr_ok) return false;
            }
            return true;
        };

        std::unordered_set<uint32_t> all_reach(bfs.begin(), bfs.end());
        ++dynamic_cf_depth_;
        bool top_all_exits_jumped = false;
        const bool cfg_ok = emit_region(all_reach, UINT32_MAX, 0u, top_all_exits_jumped);
        (void)top_all_exits_jumped;
        --dynamic_cf_depth_;
        if (!cfg_ok) return false;
    }

    // Reconstruct return value AFTER structured CFG so stage outputs (VS/FS store_output) always emit
    // at top-level function exit (never inside a loop!).
    if (has_ret_slot) {
        AirVal rv;
        if (!load_from_slot(kRetSlotVid, ret_slot, rv)) {
            rv = make_zero_val(ret_tid);
        }
        if (is_entry) {
            if (!emit_stage_outputs(rv)) return false;
        } else {
            out_ret = std::move(rv);
        }
    }
    return true;
}

NirBuildOutput lower_air_to_nir(struct ir3_compiler *compiler,
                                const AirModule &mod,
                                const AirEntryPointMeta &entry,
                                const LoweringOptions &opts) {
    static const bool sProfAir = []() { const char *e = std::getenv("NM_V2_PROFILE_KERNELS"); return e && e[0] && e[0] != '0'; }();
    if (sProfAir) {
        std::fprintf(stderr, "[NM-AIR-PROF] fn=%s fast_math=%d denorms_dis=%d\n",
                     entry.func_name.c_str(), mod.fast_math_enabled ? 1 : 0, mod.denorms_disabled ? 1 : 0);
    }
    AirToNirLowerer lowerer(compiler, mod, entry, opts);
    return lowerer.run();
}

#endif // A830_AIR_HAS_MESA

} // namespace a830::air
