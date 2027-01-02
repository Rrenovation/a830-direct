// SPDX-License-Identifier: BSD-2-Clause-Patent
// NativeMetal v59 NIR/IR3 shader optimization passes ported cleanly for Adreno 830 Gen8:
//   - Per-slot read-only SSBO/Global VA-table alias analysis
//   - Disjoint ior -> iadd (exposes contiguous vectorizable load/store offsets)
//   - Wave A3: Loop Strength Reduction (LSR) + Read-only inner guard flattening + 4x runtime partial unroll
//   - Address imul -> 24-bit umul24/imul24 lowering (single-cycle Adreno MAD24)
//   - Loop SFU sinking into conditional branches
//   - Read-only buffer binding narrowing & const-offset RO SSBO -> hardware UBO (ldc) promotion

static bool try_extract_va_table_slot(nir_def *d, uint32_t &out_slot, int depth = 0) {
    if (!d || depth > 12) return false;
    nir_instr *ins = nir_def_instr(d);
    if (!ins) return false;
    if (ins->type == nir_instr_type_intrinsic) {
        const nir_intrinsic_instr *intr = nir_instr_as_intrinsic(ins);
        if (intr->intrinsic == nir_intrinsic_load_ubo &&
            nir_src_is_const(intr->src[1])) {
            uint32_t bslot = 0u;
            if (extract_const_ssbo_slot(intr->src[0], bslot) && bslot == 31u) {
                const uint64_t bo = nir_src_as_uint(intr->src[1]);
                if ((bo & 7ULL) == 0ULL && (bo / 8ULL) < 31ULL) {
                    out_slot = static_cast<uint32_t>(bo / 8ULL);
                    return true;
                }
            }
        }
        return false;
    }
    if (ins->type != nir_instr_type_alu) return false;
    const nir_alu_instr *alu = nir_instr_as_alu(ins);
    if (alu->op == nir_op_pack_64_2x32 && alu->src[0].src.ssa) {
        return try_extract_va_table_slot(alu->src[0].src.ssa, out_slot, depth + 1);
    }
    if (alu->op == nir_op_iadd) {
        if (try_extract_va_table_slot(alu->src[0].src.ssa, out_slot, depth + 1)) return true;
        if (try_extract_va_table_slot(alu->src[1].src.ssa, out_slot, depth + 1)) return true;
    }
    return false;
}

static bool block_is_inside_any_loop(const nir_block *blk) {
    for (const nir_cf_node *p = blk ? blk->cf_node.parent : nullptr; p; p = p->parent) {
        if (p->type == nir_cf_node_loop) return true;
    }
    return false;
}

static bool def_depends_on_workgroup_xy(const nir_def *d,
                                        uint32_t comp_mask,
                                        std::unordered_set<uint64_t> &visited,
                                        int depth) {
    if (!d || comp_mask == 0u) return false;
    if (depth > 32) return true;
    const uint64_t key =
        (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(d)) << 4) |
        static_cast<uint64_t>(comp_mask & 0xFu);
    if (!visited.insert(key).second) return false;

    const nir_instr *ins = nir_def_instr(d);
    if (!ins) return true;
    switch (ins->type) {
        case nir_instr_type_load_const:
        case nir_instr_type_undef:
            return false;
        case nir_instr_type_phi:
            return true;
        case nir_instr_type_intrinsic: {
            const nir_intrinsic_instr *intr = nir_instr_as_intrinsic(ins);
            switch (intr->intrinsic) {
                case nir_intrinsic_load_workgroup_id:
                case nir_intrinsic_load_global_invocation_id:
                    return (comp_mask & 0x3u) != 0u;
                case nir_intrinsic_load_local_invocation_id:
                case nir_intrinsic_load_local_invocation_index:
                case nir_intrinsic_load_subgroup_invocation:
                case nir_intrinsic_load_workgroup_size:
                case nir_intrinsic_load_num_workgroups:
                case nir_intrinsic_load_ubo:
                case nir_intrinsic_load_preamble:
                    return false;
                default:
                    return true;
            }
        }
        case nir_instr_type_alu: {
            const nir_alu_instr *alu = nir_instr_as_alu(ins);
            const nir_op_info &info = nir_op_infos[alu->op];
            for (unsigned i = 0; i < info.num_inputs; ++i) {
                uint32_t src_mask = 0u;
                if (info.input_sizes[i] > 0) {
                    const unsigned lim = std::min<unsigned>(info.input_sizes[i], 4u);
                    for (unsigned c = 0; c < lim; ++c) {
                        src_mask |= (1u << (alu->src[i].swizzle[c] & 3u));
                    }
                } else {
                    const unsigned lim = std::min<unsigned>(d->num_components, 4u);
                    for (unsigned c = 0; c < lim; ++c) {
                        if (comp_mask & (1u << c)) {
                            src_mask |= (1u << (alu->src[i].swizzle[c] & 3u));
                        }
                    }
                }
                if (def_depends_on_workgroup_xy(alu->src[i].src.ssa, src_mask, visited, depth + 1)) {
                    return true;
                }
            }
            return false;
        }
        default:
            return true;
    }
}


uint32_t known_zero_bits_32(nir_def *d, int depth = 0) {
    if (!d || d->bit_size != 32u || d->num_components != 1u || depth > 8) return 0u;
    nir_instr *ins = nir_def_instr(d);
    if (!ins) return 0u;
    if (ins->type == nir_instr_type_load_const) {
        const nir_load_const_instr *lc = nir_instr_as_load_const(ins);
        return ~lc->value[0].u32;
    }
    if (ins->type != nir_instr_type_alu) return 0u;
    const nir_alu_instr *alu = nir_instr_as_alu(ins);
    switch (alu->op) {
        case nir_op_mov:
            return known_zero_bits_32(alu->src[0].src.ssa, depth + 1);
        case nir_op_ishl: {
            if (!nir_src_is_const(alu->src[1].src)) return 0u;
            const uint32_t sh = nir_src_as_uint(alu->src[1].src) & 31u;
            if (sh == 0u) return known_zero_bits_32(alu->src[0].src.ssa, depth + 1);
            const uint32_t low = (sh >= 32u) ? 0xFFFFFFFFu : ((1u << sh) - 1u);
            return low | (known_zero_bits_32(alu->src[0].src.ssa, depth + 1) << sh);
        }
        case nir_op_ushr: {
            if (!nir_src_is_const(alu->src[1].src)) return 0u;
            const uint32_t sh = nir_src_as_uint(alu->src[1].src) & 31u;
            const uint32_t high = (sh == 0u) ? 0u : (~0u << (32u - sh));
            return high | (known_zero_bits_32(alu->src[0].src.ssa, depth + 1) >> sh);
        }
        case nir_op_iand:
            return known_zero_bits_32(alu->src[0].src.ssa, depth + 1) |
                   known_zero_bits_32(alu->src[1].src.ssa, depth + 1);
        case nir_op_ior:
            return known_zero_bits_32(alu->src[0].src.ssa, depth + 1) &
                   known_zero_bits_32(alu->src[1].src.ssa, depth + 1);
        case nir_op_imul: {
            uint32_t zc = 0u;
            uint32_t other_z = 0u;
            for (int s = 0; s < 2; ++s) {
                if (nir_src_is_const(alu->src[s].src)) {
                    const uint32_t c = nir_src_as_uint(alu->src[s].src);
                    if (c == 0u) return 0xFFFFFFFFu;
                    zc = static_cast<uint32_t>(__builtin_ctz(c));
                    other_z = known_zero_bits_32(alu->src[1 - s].src.ssa, depth + 1);
                    break;
                }
            }
            const uint32_t z0 = known_zero_bits_32(alu->src[0].src.ssa, depth + 1);
            const uint32_t z1 = known_zero_bits_32(alu->src[1].src.ssa, depth + 1);
            const uint32_t tz0 = (~z0 == 0u) ? 32u : static_cast<uint32_t>(__builtin_ctz(~z0));
            const uint32_t tz1 = (~z1 == 0u) ? 32u : static_cast<uint32_t>(__builtin_ctz(~z1));
            const uint32_t tot = std::min(32u, std::max(zc + ((~other_z == 0u) ? 32u : static_cast<uint32_t>(__builtin_ctz(~other_z))), tz0 + tz1));
            return (tot >= 32u) ? 0xFFFFFFFFu : ((tot > 0u) ? ((1u << tot) - 1u) : 0u);
        }
        case nir_op_iadd: {
            const uint32_t z0 = known_zero_bits_32(alu->src[0].src.ssa, depth + 1);
            const uint32_t z1 = known_zero_bits_32(alu->src[1].src.ssa, depth + 1);
            const uint32_t tz0 = (~z0 == 0u) ? 32u : static_cast<uint32_t>(__builtin_ctz(~z0));
            const uint32_t tz1 = (~z1 == 0u) ? 32u : static_cast<uint32_t>(__builtin_ctz(~z1));
            const uint32_t tot = std::min(tz0, tz1);
            return (tot >= 32u) ? 0xFFFFFFFFu : ((tot > 0u) ? ((1u << tot) - 1u) : 0u);
        }
        default:
            return 0u;
    }
}

void rewrite_disjoint_ior_to_iadd(nir_shader *nir) {
    static const bool s_enable = []() {
        const char *e = std::getenv("NM_AIR_IOR_TO_IADD");
        return !e || !e[0] || e[0] != '0';
    }();
    if (!s_enable || !nir) return;

    bool progress = false;
    nir_foreach_function_impl(impl, nir) {
        bool impl_prog = false;
        nir_foreach_block(block, impl) {
            nir_foreach_instr_safe(instr, block) {
                if (instr->type != nir_instr_type_alu) continue;
                nir_alu_instr *alu = nir_instr_as_alu(instr);
                if (alu->op != nir_op_ior || alu->def.bit_size != 32u || alu->def.num_components != 1u) {
                    continue;
                }
                int c_idx = -1;
                uint32_t k = 0u;
                for (int s = 0; s < 2; ++s) {
                    if (nir_src_is_const(alu->src[s].src)) {
                        const uint32_t v = nir_src_as_uint(alu->src[s].src);
                        if (v != 0u) {
                            c_idx = s;
                            k = v;
                            break;
                        }
                    }
                }
                if (c_idx < 0) continue;
                nir_def *dyn = alu->src[1 - c_idx].src.ssa;
                if ((known_zero_bits_32(dyn) & k) != k) continue;
                nir_builder b = nir_builder_at(nir_before_instr(instr));
                nir_def *rep = nir_iadd_imm(&b, dyn, static_cast<int64_t>(static_cast<int32_t>(k)));
                nir_def_rewrite_uses(&alu->def, rep);
                nir_instr_remove(instr);
                impl_prog = true;
            }
        }
        if (impl_prog) {
            nir_progress(true, impl, nir_metadata_control_flow);
            progress = true;
        }
    }
    if (progress) {
        nir_opt_copy_prop(nir);
        nir_opt_constant_folding(nir);
        nir_opt_algebraic(nir);
        nir_opt_cse(nir);
        nir_opt_dce(nir);
    }
}


// ---- Wave A3: Loop Strength Reduction + Safe 4x Runtime Partial Unroll ----
static bool is_block_in_loop(const nir_block *blk, const nir_loop *loop) {
    for (const nir_cf_node *p = blk ? blk->cf_node.parent : nullptr; p; p = p->parent) {
        if (p == &loop->cf_node) return true;
    }
    return false;
}

static bool def_strictly_dominates_block(nir_def *d, nir_block *target) {
    if (!d || !target) return false;
    nir_instr *ins = nir_def_instr(d);
    if (!ins || !ins->block) return false;
    return nir_block_dominates(ins->block, target);
}

static void collect_loops_in_cf_list(struct exec_list *cf_list, std::vector<nir_loop *> &out, bool innermost_only) {
    foreach_list_typed(nir_cf_node, node, node, cf_list) {
        if (node->type == nir_cf_node_if) {
            nir_if *nif = nir_cf_node_as_if(node);
            collect_loops_in_cf_list(&nif->then_list, out, innermost_only);
            collect_loops_in_cf_list(&nif->else_list, out, innermost_only);
        } else if (node->type == nir_cf_node_loop) {
            nir_loop *lp = nir_cf_node_as_loop(node);
            const size_t before = out.size();
            collect_loops_in_cf_list(&lp->body, out, innermost_only);
            if (!innermost_only || out.size() == before) {
                out.push_back(lp);
            }
        }
    }
}

static bool all_uses_inside_loop(nir_def *d, nir_loop *loop) {
    nir_foreach_use_including_if(src, d) {
        if (nir_src_is_if(src)) {
            nir_if *nif = nir_src_use_if(src);
            bool in = false;
            for (const nir_cf_node *p = nif->cf_node.parent; p; p = p->parent) {
                if (p == &loop->cf_node) { in = true; break; }
            }
            if (!in) return false;
        } else {
            nir_instr *u = nir_src_use_instr(src);
            if (!u || !is_block_in_loop(u->block, loop)) return false;
        }
    }
    return true;
}

bool opt_loop_strength_reduction(nir_shader *nir) {
    static const bool s_enable = []() {
        const char *e = std::getenv("NM_AIR_OPT_LSR");
        return !e || !e[0] || e[0] != '0';
    }();
    if (!s_enable) return false;

    bool any_progress = false;
    nir_foreach_function_impl(impl, nir) {
        for (int pass = 0; pass < 2; ++pass) {
            nir_metadata_require(impl, nir_metadata_dominance);
            std::vector<nir_loop *> loops;
            collect_loops_in_cf_list(&impl->body, loops, false);
            bool pass_progress = false;

            for (nir_loop *loop : loops) {
                nir_cf_node *prev_cf = nir_cf_node_prev(&loop->cf_node);
                if (!prev_cf || prev_cf->type != nir_cf_node_block) continue;
                nir_block *pre_blk = nir_cf_node_as_block(prev_cf);
                nir_block *header = nir_loop_first_block(loop);
                if (!header) continue;

                struct CandMul {
                    nir_phi_instr *iv_phi;
                    nir_def *init_def;
                    nir_def *step_def;
                    nir_def *back_def;
                    nir_block *back_blk;
                    nir_def *off_def;
                    nir_def *stride_def;
                    nir_alu_instr *mul_alu;
                };
                std::vector<CandMul> cands;

                nir_foreach_phi(phi, header) {
                    if (phi->def.bit_size != 32 || phi->def.num_components != 1) continue;
                    if (exec_list_length(&phi->srcs) != 2) continue;

                    nir_phi_src *init_src = nullptr;
                    nir_phi_src *back_src = nullptr;
                    nir_foreach_phi_src(ps, phi) {
                        if (ps->pred == pre_blk) init_src = ps;
                        else if (is_block_in_loop(ps->pred, loop)) back_src = ps;
                    }
                    if (!init_src || !back_src || !init_src->src.ssa || !back_src->src.ssa) continue;
                    nir_def *back_def = back_src->src.ssa;
                    nir_instr *back_ins = nir_def_instr(back_def);
                    if (!back_ins || back_ins->type != nir_instr_type_alu) continue;
                    if (!nir_block_dominates(back_ins->block, back_src->pred)) continue;
                    nir_alu_instr *back_alu = nir_instr_as_alu(back_ins);
                    if (back_alu->op != nir_op_iadd) continue;
                    if (back_alu->src[0].swizzle[0] != 0 || back_alu->src[1].swizzle[0] != 0) continue;

                    nir_def *step_def = nullptr;
                    if (back_alu->src[0].src.ssa == &phi->def) step_def = back_alu->src[1].src.ssa;
                    else if (back_alu->src[1].src.ssa == &phi->def) step_def = back_alu->src[0].src.ssa;
                    if (!step_def || !def_strictly_dominates_block(step_def, pre_blk)) continue;
                    if (!def_strictly_dominates_block(init_src->src.ssa, pre_blk)) continue;

                    auto try_collect_mul = [&](nir_alu_instr *mul_alu, nir_def *iv_or_add, nir_def *off_def) {
                        if (mul_alu->op != nir_op_imul || mul_alu->def.bit_size != 32 ||
                            mul_alu->def.num_components != 1) return;
                        if (mul_alu->src[0].swizzle[0] != 0 || mul_alu->src[1].swizzle[0] != 0) return;
                        if (!is_block_in_loop(mul_alu->instr.block, loop)) return;
                        nir_def *stride = nullptr;
                        if (mul_alu->src[0].src.ssa == iv_or_add) stride = mul_alu->src[1].src.ssa;
                        else if (mul_alu->src[1].src.ssa == iv_or_add) stride = mul_alu->src[0].src.ssa;
                        if (!stride || !def_strictly_dominates_block(stride, pre_blk)) return;
                        // Skip tiny power-of-two/zero constant strides already lowered to cheap shifts.
                        if (nir_def_instr(stride)->type == nir_instr_type_load_const) {
                            uint32_t sc = nir_instr_as_load_const(nir_def_instr(stride))->value[0].u32;
                            if (sc == 0u || (sc & (sc - 1u)) == 0u) return;
                        }
                        if (!all_uses_inside_loop(&mul_alu->def, loop)) return;
                        cands.push_back(CandMul{phi, init_src->src.ssa, step_def, back_def,
                                               back_src->pred, off_def, stride, mul_alu});
                    };

                    nir_foreach_use(u, &phi->def) {
                        if (nir_src_is_if(u)) continue;
                        nir_instr *uins = nir_src_use_instr(u);
                        if (!uins || uins->type != nir_instr_type_alu) continue;
                        nir_alu_instr *ualu = nir_instr_as_alu(uins);
                        if (ualu->op == nir_op_imul) {
                            try_collect_mul(ualu, &phi->def, nullptr);
                        } else if (ualu->op == nir_op_iadd && ualu != back_alu &&
                                   ualu->def.bit_size == 32 && ualu->def.num_components == 1 &&
                                   ualu->src[0].swizzle[0] == 0 && ualu->src[1].swizzle[0] == 0 &&
                                   is_block_in_loop(ualu->instr.block, loop)) {
                            nir_def *off = (ualu->src[0].src.ssa == &phi->def) ? ualu->src[1].src.ssa : ualu->src[0].src.ssa;
                            if (off && def_strictly_dominates_block(off, pre_blk)) {
                                nir_foreach_use(u2, &ualu->def) {
                                    if (nir_src_is_if(u2)) continue;
                                    nir_instr *u2ins = nir_src_use_instr(u2);
                                    if (u2ins && u2ins->type == nir_instr_type_alu) {
                                        try_collect_mul(nir_instr_as_alu(u2ins), &ualu->def, off);
                                    }
                                }
                            }
                        }
                    }
                }

                if (cands.empty()) continue;
                nir_builder b = nir_builder_create(impl);
                for (const CandMul &c : cands) {
                    if (list_is_empty(&c.mul_alu->def.uses)) continue;
                    b.cursor = nir_after_block_before_jump(pre_blk);
                    nir_def *base = c.off_def ? nir_iadd(&b, c.init_def, c.off_def) : c.init_def;
                    nir_def *acc_init = nir_imul(&b, base, c.stride_def);
                    nir_def *acc_step = nir_imul(&b, c.step_def, c.stride_def);

                    nir_phi_instr *acc_phi = nir_phi_instr_create(nir);
                    nir_def_init(&acc_phi->instr, &acc_phi->def, 1, 32);
                    nir_phi_instr_add_src(acc_phi, pre_blk, acc_init);
                    b.cursor = nir_after_instr(nir_def_instr(c.back_def));
                    nir_def *acc_next = nir_iadd(&b, &acc_phi->def, acc_step);
                    nir_phi_instr_add_src(acc_phi, c.back_blk, acc_next);
                    b.cursor = nir_before_block(header);
                    nir_builder_instr_insert(&b, &acc_phi->instr);

                    nir_def_rewrite_uses(&c.mul_alu->def, &acc_phi->def);
                    pass_progress = true;
                }
            }
            if (!pass_progress) break;
            any_progress = true;
            nir_opt_copy_prop(nir);
            nir_opt_constant_folding(nir);
            nir_opt_algebraic(nir);
            nir_opt_dce(nir);
            nir_opt_cse(nir);
        }
    }
    return any_progress;
}

static bool cf_list_has_only_simple_alu_or_const(nir_block *blk) {
    nir_foreach_instr(instr, blk) {
        if (instr->type == nir_instr_type_phi ||
            instr->type == nir_instr_type_load_const ||
            instr->type == nir_instr_type_undef ||
            instr->type == nir_instr_type_alu) {
            continue;
        }
        return false;
    }
    return true;
}

static bool check_unroll_loop_safety(nir_loop *loop, nir_if *&out_exit_if,
                                     bool &out_break_in_then, bool &out_bottom_tested,
                                     bool ro_only, unsigned max_inner_ifs, unsigned max_loads) {
    out_exit_if = nullptr;
    out_break_in_then = false;
    out_bottom_tested = false;

    unsigned instr_cnt = 0;
    unsigned load_cnt = 0;
    unsigned inner_if_cnt = 0;
    std::vector<nir_if *> top_exits;

    // Recursive walk inside loop body to count instructions and reject nested loops/atomics/barriers/extra jumps
    std::function<bool(struct exec_list *, bool)> inspect = [&](struct exec_list *lst, bool top_level) -> bool {
        foreach_list_typed(nir_cf_node, node, node, lst) {
            if (node->type == nir_cf_node_loop) return false;
            if (node->type == nir_cf_node_if) {
                nir_if *nif = nir_cf_node_as_if(node);
                auto is_single_break_list = [](struct exec_list *bl) -> bool {
                    if (exec_list_length(bl) != 1) return false;
                    nir_cf_node *n = exec_node_data(nir_cf_node, exec_list_get_head(bl), node);
                    if (n->type != nir_cf_node_block) return false;
                    nir_block *b = nir_cf_node_as_block(n);
                    nir_instr *first = nir_block_first_instr(b);
                    nir_instr *last = nir_block_last_instr(b);
                    return first && first == last && first->type == nir_instr_type_jump &&
                           nir_instr_as_jump(first)->type == nir_jump_break;
                };
                auto is_completely_empty_list = [](struct exec_list *el) -> bool {
                    if (exec_list_length(el) != 1) return false;
                    nir_cf_node *n = exec_node_data(nir_cf_node, exec_list_get_head(el), node);
                    if (n->type != nir_cf_node_block) return false;
                    nir_block *b = nir_cf_node_as_block(n);
                    return exec_list_is_empty(&b->instr_list);
                };
                if (top_level && is_single_break_list(&nif->then_list) && is_completely_empty_list(&nif->else_list)) {
                    top_exits.push_back(nif);
                    out_break_in_then = true;
                    continue;
                }
                if (top_level && is_single_break_list(&nif->else_list) && is_completely_empty_list(&nif->then_list)) {
                    top_exits.push_back(nif);
                    out_break_in_then = false;
                    continue;
                }
                inner_if_cnt++;
                if (inner_if_cnt > max_inner_ifs) return false;
                if (!inspect(&nif->then_list, false) || !inspect(&nif->else_list, false)) return false;
                continue;
            }
            nir_block *b = nir_cf_node_as_block(node);
            nir_foreach_instr(ins, b) {
                if (ins->type == nir_instr_type_jump) return false;
                if (ins->type == nir_instr_type_call) return false;
                if (ins->type == nir_instr_type_tex) ++load_cnt;
                if (ins->type == nir_instr_type_intrinsic) {
                    const nir_intrinsic_op op = nir_instr_as_intrinsic(ins)->intrinsic;
                    if (op == nir_intrinsic_barrier ||
                        op == nir_intrinsic_demote ||
                        op == nir_intrinsic_demote_if ||
                        op == nir_intrinsic_terminate ||
                        op == nir_intrinsic_terminate_if ||
                        op == nir_intrinsic_ssbo_atomic ||
                        op == nir_intrinsic_ssbo_atomic_swap ||
                        op == nir_intrinsic_global_atomic ||
                        op == nir_intrinsic_global_atomic_swap ||
                        op == nir_intrinsic_shared_atomic ||
                        op == nir_intrinsic_shared_atomic_swap ||
                        op == nir_intrinsic_image_atomic ||
                        op == nir_intrinsic_image_atomic_swap ||
                        op == nir_intrinsic_bindless_image_atomic ||
                        op == nir_intrinsic_bindless_image_atomic_swap) {
                        return false;
                    }
                    if (ro_only &&
                        (op == nir_intrinsic_store_ssbo ||
                         op == nir_intrinsic_store_global ||
                         op == nir_intrinsic_store_shared ||
                         op == nir_intrinsic_image_store ||
                         op == nir_intrinsic_bindless_image_store ||
                         op == nir_intrinsic_store_output ||
                         op == nir_intrinsic_store_deref)) {
                        return false;
                    }
                    if (op == nir_intrinsic_load_ssbo ||
                        op == nir_intrinsic_load_global ||
                        op == nir_intrinsic_load_shared ||
                        op == nir_intrinsic_image_load ||
                        op == nir_intrinsic_bindless_image_load) {
                        ++load_cnt;
                    }
                }
                if (ins->type != nir_instr_type_phi &&
                    ins->type != nir_instr_type_load_const &&
                    ins->type != nir_instr_type_undef) {
                    ++instr_cnt;
                }
            }
        }
        return true;
    };

    if (!inspect(&loop->body, true)) return false;
    const unsigned max_instr = ro_only ? 36u : 48u;
    if (top_exits.size() != 1 || load_cnt == 0u || load_cnt > max_loads ||
        instr_cnt < 3u || instr_cnt > max_instr) return false;
    out_exit_if = top_exits[0];

    nir_cf_node *next_after_if = nir_cf_node_next(&out_exit_if->cf_node);
    bool empty_after = (next_after_if && next_after_if->type == nir_cf_node_block &&
                        nir_cf_node_is_last(next_after_if) &&
                        exec_list_is_empty(&nir_cf_node_as_block(next_after_if)->instr_list));
    if (empty_after) {
        // Also ensure block right before exit_if exists so LCSSA out stores have a landing spot
        nir_cf_node *prev_if = nir_cf_node_prev(&out_exit_if->cf_node);
        if (!prev_if || prev_if->type != nir_cf_node_block) return false;
        out_bottom_tested = true;
        return true;
    }

    // Top-tested: exit_if must come immediately after header_blk (with only pure ALU/const/phi)
    nir_cf_node *prev_if = nir_cf_node_prev(&out_exit_if->cf_node);
    if (!prev_if || prev_if != &nir_loop_first_block(loop)->cf_node) return false;
    if (!cf_list_has_only_simple_alu_or_const(nir_cf_node_as_block(prev_if))) return false;
    out_bottom_tested = false;
    return true;
}

bool opt_flatten_ro_ine_guard_in_loops(nir_shader *nir) {
    static const bool s_enable = []() {
        const char *e = std::getenv("NM_AIR_FLATTEN_RO_INE_IF");
        return !e || !e[0] || e[0] != '0';
    }();
    static const bool s_debug = []() {
        const char *e = std::getenv("NM_AIR_DEBUG_FLATTEN");
        return e && e[0] == '1';
    }();
    if (!s_enable || nir->info.stage != MESA_SHADER_COMPUTE) return false;

    bool has_device_barrier = false;
    bool has_unknown_write = false;
    uint64_t written_ssbo_slots = 0ULL;

    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                switch (intr->intrinsic) {
                    case nir_intrinsic_store_ssbo: {
                        uint32_t slot = 0u;
                        if (extract_const_ssbo_slot(intr->src[1], slot)) {
                            written_ssbo_slots |= (1ULL << slot);
                        } else {
                            has_unknown_write = true;
                        }
                        break;
                    }
                    case nir_intrinsic_ssbo_atomic:
                    case nir_intrinsic_ssbo_atomic_swap: {
                        uint32_t slot = 0u;
                        if (extract_const_ssbo_slot(intr->src[0], slot)) {
                            written_ssbo_slots |= (1ULL << slot);
                        } else {
                            has_unknown_write = true;
                        }
                        break;
                    }
                    case nir_intrinsic_store_global: {
                        uint32_t va_slot = 0u;
                        if (try_extract_va_table_slot(intr->src[1].ssa, va_slot)) {
                            written_ssbo_slots |= (1ULL << va_slot);
                        } else {
                            has_unknown_write = true;
                        }
                        break;
                    }
                    case nir_intrinsic_store_global_2x32:
                    case nir_intrinsic_global_atomic:
                    case nir_intrinsic_global_atomic_swap:
                        has_unknown_write = true;
                        break;
                    case nir_intrinsic_barrier: {
                        const uint32_t modes = static_cast<uint32_t>(nir_intrinsic_memory_modes(intr));
                        if (modes & (nir_var_mem_ssbo | nir_var_mem_global)) {
                            has_device_barrier = true;
                        }
                        break;
                    }
                    default:
                        break;
                }
            }
        }
    }
    (void)has_device_barrier;
    if (has_unknown_write) return false;

    std::function<bool(struct exec_list *)> cf_list_has_device_barrier = [&](struct exec_list *lst) -> bool {
        foreach_list_typed(nir_cf_node, node, node, lst) {
            if (node->type == nir_cf_node_block) {
                nir_block *blk = nir_cf_node_as_block(node);
                nir_foreach_instr(ins, blk) {
                    if (ins->type != nir_instr_type_intrinsic) continue;
                    const nir_intrinsic_instr *intr = nir_instr_as_intrinsic(ins);
                    if (intr->intrinsic == nir_intrinsic_barrier) {
                        const uint32_t modes = static_cast<uint32_t>(nir_intrinsic_memory_modes(intr));
                        if (modes & (nir_var_mem_ssbo | nir_var_mem_global)) {
                            return true;
                        }
                    }
                }
            } else if (node->type == nir_cf_node_if) {
                nir_if *nif = nir_cf_node_as_if(node);
                if (cf_list_has_device_barrier(&nif->then_list) ||
                    cf_list_has_device_barrier(&nif->else_list)) {
                    return true;
                }
            } else if (node->type == nir_cf_node_loop) {
                nir_loop *nested = nir_cf_node_as_loop(node);
                if (cf_list_has_device_barrier(&nested->body)) {
                    return true;
                }
            }
        }
        return false;
    };

    auto is_ine_guard_for_body = [](nir_def *cond_ssa, bool body_is_then) -> bool {
        bool negated = false;
        nir_def *cur = cond_ssa;
        for (int depth = 0; depth < 4 && cur; ++depth) {
            nir_instr *ci = nir_def_instr(cur);
            if (!ci || ci->type != nir_instr_type_alu) return false;
            nir_alu_instr *calu = nir_instr_as_alu(ci);
            if (calu->op == nir_op_inot && calu->src[0].swizzle[0] == 0) {
                negated = !negated;
                cur = calu->src[0].src.ssa;
                continue;
            }
            if (calu->op == nir_op_ine) {
                return (body_is_then != negated);
            }
            if (calu->op == nir_op_ieq) {
                return (body_is_then == negated);
            }
            return false;
        }
        return false;
    };

    bool any_progress = false;
    unsigned flattened_count = 0u;
    nir_foreach_function_impl(impl, nir) {
        std::vector<nir_loop *> loops;
        collect_loops_in_cf_list(&impl->body, loops, true);
        if (loops.empty()) continue;

        bool impl_changed = false;
        nir_builder b = nir_builder_create(impl);

        for (nir_loop *loop : loops) {
            if (cf_list_has_device_barrier(&loop->body)) continue;
            std::vector<nir_if *> candidate_ifs;
            foreach_list_typed(nir_cf_node, node, node, &loop->body) {
                if (node->type == nir_cf_node_if) {
                    candidate_ifs.push_back(nir_cf_node_as_if(node));
                }
            }
            for (nir_if *nif : candidate_ifs) {
                if (exec_list_length(&nif->then_list) != 1 ||
                    exec_list_length(&nif->else_list) != 1) {
                    continue;
                }
                nir_cf_node *tn = exec_node_data(nir_cf_node, exec_list_get_head(&nif->then_list), node);
                nir_cf_node *en = exec_node_data(nir_cf_node, exec_list_get_head(&nif->else_list), node);
                if (!tn || tn->type != nir_cf_node_block ||
                    !en || en->type != nir_cf_node_block) {
                    continue;
                }
                nir_block *tb = nir_cf_node_as_block(tn);
                nir_block *eb = nir_cf_node_as_block(en);
                const bool t_empty = exec_list_is_empty(&tb->instr_list);
                const bool e_empty = exec_list_is_empty(&eb->instr_list);
                if (t_empty == e_empty) continue;

                const bool body_is_then = e_empty;
                nir_block *body_blk = body_is_then ? tb : eb;
                nir_block *empty_blk = body_is_then ? eb : tb;

                if (!is_ine_guard_for_body(nif->condition.ssa, body_is_then)) continue;

                bool body_ok = true;
                unsigned ssbo_loads = 0u;
                unsigned nonconst_instrs = 0u;
                nir_foreach_instr(ins, body_blk) {
                    if (ins->type == nir_instr_type_jump ||
                        ins->type == nir_instr_type_call ||
                        ins->type == nir_instr_type_tex ||
                        ins->type == nir_instr_type_phi) {
                        body_ok = false;
                        break;
                    }
                    if (ins->type == nir_instr_type_intrinsic) {
                        nir_intrinsic_instr *intr = nir_instr_as_intrinsic(ins);
                        if (intr->intrinsic == nir_intrinsic_load_ssbo) {
                            uint32_t slot = 0u;
                            if (!extract_const_ssbo_slot(intr->src[0], slot) ||
                                (written_ssbo_slots & (1ULL << slot)) != 0ULL) {
                                body_ok = false;
                                break;
                            }
                            ++ssbo_loads;
                        } else if (intr->intrinsic != nir_intrinsic_load_ubo &&
                                   intr->intrinsic != nir_intrinsic_load_ubo_vec4) {
                            // Default-deny all other loads (incl. raw load_global with no hw bounds check).
                            body_ok = false;
                            break;
                        }
                    }
                    if (ins->type != nir_instr_type_load_const &&
                        ins->type != nir_instr_type_undef) {
                        ++nonconst_instrs;
                    }
                }
                if (!body_ok || ssbo_loads == 0u || ssbo_loads > 2u ||
                    nonconst_instrs < 1u || nonconst_instrs > 32u) {
                    continue;
                }

                nir_cf_node *next_cf = nir_cf_node_next(&nif->cf_node);
                if (!next_cf || next_cf->type != nir_cf_node_block) continue;
                nir_block *after_if_blk = nir_cf_node_as_block(next_cf);

                bool phis_ok = true;
                nir_foreach_phi(phi, after_if_blk) {
                    if (exec_list_length(&phi->srcs) != 2) {
                        phis_ok = false;
                        break;
                    }
                    bool has_body_pred = false, has_empty_pred = false;
                    nir_foreach_phi_src(ps, phi) {
                        if (ps->pred == body_blk) has_body_pred = true;
                        else if (ps->pred == empty_blk) has_empty_pred = true;
                    }
                    if (!has_body_pred || !has_empty_pred) {
                        phis_ok = false;
                        break;
                    }
                }
                if (!phis_ok) continue;

                nir_def *cond_ssa = nif->condition.ssa;
                nir_foreach_instr_safe(ins, body_blk) {
                    nir_instr_move(nir_before_cf_node(&nif->cf_node), ins);
                }

                nir_foreach_phi_safe(phi, after_if_blk) {
                    nir_def *val_body = nullptr;
                    nir_def *val_empty = nullptr;
                    nir_foreach_phi_src(ps, phi) {
                        if (ps->pred == body_blk) val_body = ps->src.ssa;
                        else if (ps->pred == empty_blk) val_empty = ps->src.ssa;
                    }
                    nir_def *then_val = body_is_then ? val_body : val_empty;
                    nir_def *else_val = body_is_then ? val_empty : val_body;
                    b.cursor = nir_before_cf_node(&nif->cf_node);
                    nir_def *sel = nir_bcsel(&b, cond_ssa, then_val, else_val);
                    nir_def_rewrite_uses(&phi->def, sel);
                    nir_instr_remove(&phi->instr);
                }

                nir_cf_node_remove(&nif->cf_node);
                impl_changed = true;
                any_progress = true;
                ++flattened_count;
            }
        }

        if (impl_changed) {
            (void)nir_progress(true, impl, nir_metadata_none);
        }
    }
    if (s_debug && flattened_count > 0u) {
        std::fprintf(stderr, "[NM_AIR_FLATTEN] shader=%s flattened=%u\n",
                     (nir->info.name && nir->info.name[0]) ? nir->info.name : "<anon>",
                     flattened_count);
    }
    return any_progress;
}

bool opt_partial_unroll_4x(nir_shader *nir) {
    static const bool s_enable_all = []() {
        const char *e = std::getenv("NM_AIR_OPT_UNROLL4");
        return e && e[0] == '1';
    }();
    static const bool s_enable_ro = []() {
        const char *e = std::getenv("NM_AIR_OPT_UNROLL4_RO");
        return e && e[0] == '1';
    }();
    static const bool s_enable_ro_noif = []() {
        const char *e = std::getenv("NM_AIR_OPT_UNROLL4_RO_NOIF");
        return !e || !e[0] || e[0] != '0';
    }();
    static const unsigned s_max_inner_ifs = []() -> unsigned {
        const char *e = std::getenv("NM_AIR_UNROLL4_ALLOW_INNER_IF");
        if (e && e[0]) return static_cast<unsigned>(std::strtoul(e, nullptr, 10));
        return 1u;
    }();
    static const bool s_allow_strided = []() {
        const char *e = std::getenv("NM_AIR_UNROLL4_ALLOW_STRIDED");
        return e && e[0] == '1';
    }();
    static const unsigned s_contig_max_loads = []() -> unsigned {
        const char *e = std::getenv("NM_AIR_UNROLL4_CONTIG_MAX_LOADS");
        if (e && e[0]) {
            const unsigned long v = std::strtoul(e, nullptr, 10);
            if (v >= 1ul && v <= 8ul) return static_cast<unsigned>(v);
        }
        return 3u;
    }();
    static const bool s_allow_ro_tex = []() {
        const char *e = std::getenv("NM_AIR_UNROLL4_RO_TEX");
        return !e || !e[0] || e[0] != '0';
    }();
    if ((!s_enable_all && !s_enable_ro && !s_enable_ro_noif) || nir->info.stage != MESA_SHADER_COMPUTE) return false;
    const bool ro_only = !s_enable_all;
    const unsigned max_inner_ifs = s_enable_all ? 8u : (s_enable_ro ? s_max_inner_ifs : 0u);
    const bool gate_ro_noif = (ro_only && !s_enable_ro && !s_allow_strided);
    const unsigned max_loads = s_enable_all ? 32u : (gate_ro_noif ? std::max(s_contig_max_loads, s_allow_ro_tex ? 3u : 2u) : 2u);

    auto loop_eligible_for_ro_noif_unroll = [&](nir_loop *loop, nir_phi_instr *iv_phi) -> bool {
        nir_block *header_blk = nir_loop_first_block(loop);
        auto is_header_iv_phi = [&](nir_def *d) -> bool {
            if (!d) return false;
            if (d == &iv_phi->def) return true;
            nir_instr *di = nir_def_instr(d);
            return di && di->type == nir_instr_type_phi && di->block == header_blk;
        };
        struct AddrCheck {
            bool uses_iv;
            bool bad_mul;
        };
        auto is_small_const = [](nir_def *d) -> bool {
            if (!d) return false;
            nir_instr *di = nir_def_instr(d);
            if (!di || di->type != nir_instr_type_load_const) return false;
            const nir_load_const_instr *lc = nir_instr_as_load_const(di);
            return lc->def.bit_size <= 32u && lc->value[0].u64 <= 16ULL;
        };
        std::unordered_map<nir_def *, AddrCheck> memo;
        std::function<AddrCheck(nir_def *, int)> check_addr = [&](nir_def *d, int depth) -> AddrCheck {
            if (!d || depth > 24) return {false, false};
            if (is_header_iv_phi(d)) return {true, false};
            auto it = memo.find(d);
            if (it != memo.end()) return it->second;
            memo[d] = {false, false};
            nir_instr *di = nir_def_instr(d);
            if (!di || !di->block || !is_block_in_loop(di->block, loop) ||
                di->type != nir_instr_type_alu) {
                return {false, false};
            }
            const nir_alu_instr *alu = nir_instr_as_alu(di);
            const unsigned nsrc = nir_op_infos[alu->op].num_inputs;
            bool any_iv = false;
            bool any_bad = false;
            if (alu->op == nir_op_imul || alu->op == nir_op_umul24 || alu->op == nir_op_imul24 ||
                alu->op == nir_op_imul_2x32_64 || alu->op == nir_op_umul_2x32_64) {
                AddrCheck c0 = check_addr(alu->src[0].src.ssa, depth + 1);
                AddrCheck c1 = check_addr(alu->src[1].src.ssa, depth + 1);
                any_iv = c0.uses_iv || c1.uses_iv;
                any_bad = c0.bad_mul || c1.bad_mul;
                if ((c0.uses_iv && !is_small_const(alu->src[1].src.ssa)) ||
                    (c1.uses_iv && !is_small_const(alu->src[0].src.ssa))) {
                    any_bad = true;
                }
            } else {
                for (unsigned i = 0; i < nsrc; ++i) {
                    AddrCheck ci = check_addr(alu->src[i].src.ssa, depth + 1);
                    any_iv |= ci.uses_iv;
                    any_bad |= ci.bad_mul;
                }
            }
            AddrCheck res{any_iv, any_bad};
            memo[d] = res;
            return res;
        };

        bool has_buf_load = false;
        bool bad = false;
        std::function<void(struct exec_list *)> scan = [&](struct exec_list *lst) {
            if (bad) return;
            foreach_list_typed(nir_cf_node, node, node, lst) {
                if (bad) return;
                if (node->type == nir_cf_node_if) {
                    nir_if *nif = nir_cf_node_as_if(node);
                    scan(&nif->then_list);
                    scan(&nif->else_list);
                    continue;
                }
                if (node->type != nir_cf_node_block) continue;
                nir_block *blk = nir_cf_node_as_block(node);
                nir_foreach_instr(ins, blk) {
                    if (ins->type == nir_instr_type_tex) {
                        if (!s_allow_ro_tex) {
                            bad = true;
                            return;
                        }
                        nir_tex_instr *tex = nir_instr_as_tex(ins);
                        if (tex->op != nir_texop_txf && tex->op != nir_texop_tex && tex->op != nir_texop_txl) {
                            bad = true;
                            return;
                        }
                        has_buf_load = true;
                        for (unsigned si = 0; si < tex->num_srcs; ++si) {
                            AddrCheck ac = check_addr(tex->src[si].src.ssa, 0);
                            if (ac.bad_mul) {
                                bad = true;
                                return;
                            }
                        }
                        continue;
                    }
                    if (ins->type != nir_instr_type_intrinsic) continue;
                    nir_intrinsic_instr *intr = nir_instr_as_intrinsic(ins);
                    const nir_intrinsic_op op = intr->intrinsic;
                    if (op == nir_intrinsic_image_load ||
                        op == nir_intrinsic_bindless_image_load ||
                        op == nir_intrinsic_load_shared ||
                        op == nir_intrinsic_store_shared) {
                        bad = true;
                        return;
                    }
                    if (op == nir_intrinsic_load_ssbo || op == nir_intrinsic_load_global) {
                        has_buf_load = true;
                        nir_def *addr = (op == nir_intrinsic_load_ssbo) ? intr->src[1].ssa : intr->src[0].ssa;
                        AddrCheck ac = check_addr(addr, 0);
                        if (ac.bad_mul) {
                            bad = true;
                            return;
                        }
                    }
                }
            }
        };
        scan(&loop->body);
        return !bad && has_buf_load;
    };

    bool any_progress = false;
    nir_foreach_function_impl(impl, nir) {
        nir_metadata_require(impl, nir_metadata_dominance);
        std::vector<nir_loop *> loops;
        collect_loops_in_cf_list(&impl->body, loops, true);
        if (loops.empty()) continue;

        nir_builder b = nir_builder_create(impl);
        bool impl_changed = false;

        for (nir_loop *loop : loops) {
            nir_cf_node *prev_cf = nir_cf_node_prev(&loop->cf_node);
            nir_cf_node *next_cf = nir_cf_node_next(&loop->cf_node);
            if (!prev_cf || prev_cf->type != nir_cf_node_block ||
                !next_cf || next_cf->type != nir_cf_node_block) continue;
            nir_block *pre_blk = nir_cf_node_as_block(prev_cf);
            nir_block *after_blk = nir_cf_node_as_block(next_cf);
            nir_block *header_blk = nir_loop_first_block(loop);

            nir_if *exit_if = nullptr;
            bool break_in_then = false;
            bool bottom_tested = false;
            if (!check_unroll_loop_safety(loop, exit_if, break_in_then, bottom_tested,
                                          ro_only, max_inner_ifs, max_loads)) continue;

            // Decode condition (peel optional inot)
            nir_def *cond_def = exit_if->condition.ssa;
            bool has_inot = false;
            nir_instr *cins = nir_def_instr(cond_def);
            if (cins && cins->type == nir_instr_type_alu &&
                nir_instr_as_alu(cins)->op == nir_op_inot &&
                nir_instr_as_alu(cins)->src[0].swizzle[0] == 0) {
                has_inot = true;
                cond_def = nir_instr_as_alu(cins)->src[0].src.ssa;
                cins = nir_def_instr(cond_def);
            }
            if (!cins || cins->type != nir_instr_type_alu) continue;
            nir_alu_instr *cmp_alu = nir_instr_as_alu(cins);
            if (cmp_alu->src[0].swizzle[0] != 0 || cmp_alu->src[1].swizzle[0] != 0) continue;
            const nir_op cmp_op = cmp_alu->op;
            if (cmp_op != nir_op_ieq && cmp_op != nir_op_ine &&
                cmp_op != nir_op_ult && cmp_op != nir_op_uge &&
                cmp_op != nir_op_ilt && cmp_op != nir_op_ige) continue;
            if (cmp_alu->src[0].src.ssa->bit_size != 32 ||
                cmp_alu->src[1].src.ssa->bit_size != 32) continue;

            const bool break_when_true = (break_in_then != has_inot);
            nir_def *lhs = cmp_alu->src[0].src.ssa;
            nir_def *rhs = cmp_alu->src[1].src.ssa;
            if (!def_strictly_dominates_block(rhs, pre_blk)) continue;

            // Match IV phi whose init/step yield an exact dynamic trip count
            nir_phi_instr *matched_phi = nullptr;
            nir_def *init_def = nullptr;
            uint32_t step_val = 0;
            uint32_t step_shift = 0;
            bool cmp_pre_inc = false;
            nir_foreach_phi(phi, header_blk) {
                if (phi->def.bit_size != 32 || phi->def.num_components != 1) continue;
                if (exec_list_length(&phi->srcs) != 2) continue;
                nir_phi_src *init_src = nullptr, *back_src = nullptr;
                nir_foreach_phi_src(ps, phi) {
                    if (ps->pred == pre_blk) init_src = ps;
                    else if (is_block_in_loop(ps->pred, loop)) back_src = ps;
                }
                if (!init_src || !back_src || !init_src->src.ssa || !back_src->src.ssa) continue;
                if (!def_strictly_dominates_block(init_src->src.ssa, pre_blk)) continue;
                nir_instr *bins = nir_def_instr(back_src->src.ssa);
                if (!bins || bins->type != nir_instr_type_alu) continue;
                nir_alu_instr *balu = nir_instr_as_alu(bins);
                if (balu->op != nir_op_iadd) continue;
                if (balu->src[0].swizzle[0] != 0 || balu->src[1].swizzle[0] != 0) continue;
                nir_def *sdef = nullptr;
                if (balu->src[0].src.ssa == &phi->def) sdef = balu->src[1].src.ssa;
                else if (balu->src[1].src.ssa == &phi->def) sdef = balu->src[0].src.ssa;
                if (!sdef || nir_def_instr(sdef)->type != nir_instr_type_load_const) continue;
                uint32_t sv = nir_instr_as_load_const(nir_def_instr(sdef))->value[0].u32;
                if (sv == 0 || sv > 1024 || (sv & (sv - 1u)) != 0u) continue;

                bool is_pre_inc = false;
                if (bottom_tested) {
                    if (lhs == back_src->src.ssa) {
                        is_pre_inc = false;
                    } else if (lhs == &phi->def) {
                        is_pre_inc = true;
                    } else {
                        continue;
                    }
                } else {
                    if (lhs != &phi->def) continue;
                }

                matched_phi = phi;
                init_def = init_src->src.ssa;
                step_val = sv;
                step_shift = static_cast<uint32_t>(__builtin_ctz(sv));
                cmp_pre_inc = is_pre_inc;
                break;
            }
            if (!matched_phi) continue;
            if (gate_ro_noif && !loop_eligible_for_ro_noif_unroll(loop, matched_phi)) continue;

            uint32_t unroll_k = 4u;
            if (gate_ro_noif) {
                static const uint32_t s_wide_factor = []() -> uint32_t {
                    const char *e = std::getenv("NM_AIR_UNROLL_RO_WIDE_FACTOR");
                    if (e && e[0] == '4') return 4u;
                    return 2u;
                }();
                bool has_wide_ro_load = false;
                unsigned loop_nonconst_cnt = 0u;
                std::function<void(struct exec_list *)> count_wide = [&](struct exec_list *lst) {
                    foreach_list_typed(nir_cf_node, node, node, lst) {
                        if (node->type == nir_cf_node_if) {
                            nir_if *nif = nir_cf_node_as_if(node);
                            count_wide(&nif->then_list);
                            count_wide(&nif->else_list);
                        } else if (node->type == nir_cf_node_block) {
                            nir_block *blk = nir_cf_node_as_block(node);
                            nir_foreach_instr(ins, blk) {
                                if (ins->type != nir_instr_type_phi &&
                                    ins->type != nir_instr_type_load_const &&
                                    ins->type != nir_instr_type_undef) {
                                    ++loop_nonconst_cnt;
                                }
                                if (ins->type == nir_instr_type_intrinsic) {
                                    nir_intrinsic_instr *intr = nir_instr_as_intrinsic(ins);
                                    if ((intr->intrinsic == nir_intrinsic_load_ssbo ||
                                         intr->intrinsic == nir_intrinsic_load_global) &&
                                        intr->def.num_components >= 2u) {
                                        has_wide_ro_load = true;
                                    }
                                }
                            }
                        }
                    }
                };
                count_wide(&loop->body);
                if (has_wide_ro_load && loop_nonconst_cnt >= 14u && s_wide_factor == 2u) {
                    unroll_k = 2u;
                }
            }

            // Validate comparison semantics -> build trips in pre_blk
            b.cursor = nir_after_block_before_jump(pre_blk);
            nir_def *trips = nullptr;
            if (bottom_tested && !cmp_pre_inc) {
                if ((cmp_op == nir_op_ieq && break_when_true && step_val == 1u) ||
                    (cmp_op == nir_op_ine && !break_when_true && step_val == 1u)) {
                    trips = nir_isub(&b, rhs, init_def);
                } else if ((cmp_op == nir_op_ult && !break_when_true) ||
                           (cmp_op == nir_op_uge && break_when_true)) {
                    nir_def *more = nir_ult(&b, init_def, rhs);
                    nir_def *diff = nir_iadd_imm(&b, nir_isub(&b, rhs, init_def), -1);
                    nir_def *extra = (step_shift > 0) ? nir_ushr_imm(&b, diff, step_shift) : diff;
                    trips = nir_iadd_imm(&b, nir_bcsel(&b, more, extra, nir_imm_int(&b, 0)), 1);
                } else if ((cmp_op == nir_op_ilt && !break_when_true) ||
                           (cmp_op == nir_op_ige && break_when_true)) {
                    nir_def *more = nir_ilt(&b, init_def, rhs);
                    nir_def *diff = nir_iadd_imm(&b, nir_isub(&b, rhs, init_def), -1);
                    nir_def *extra = (step_shift > 0) ? nir_ushr_imm(&b, diff, step_shift) : diff;
                    trips = nir_iadd_imm(&b, nir_bcsel(&b, more, extra, nir_imm_int(&b, 0)), 1);
                }
            } else if (bottom_tested && cmp_pre_inc) {
                if ((cmp_op == nir_op_ieq && break_when_true && step_val == 1u) ||
                    (cmp_op == nir_op_ine && !break_when_true && step_val == 1u)) {
                    trips = nir_iadd_imm(&b, nir_isub(&b, rhs, init_def), 1);
                } else if ((cmp_op == nir_op_ult && !break_when_true) ||
                           (cmp_op == nir_op_uge && break_when_true)) {
                    nir_def *more = nir_ult(&b, init_def, rhs);
                    nir_def *num = nir_iadd_imm(&b, nir_isub(&b, rhs, init_def), static_cast<int64_t>(step_val - 1u));
                    nir_def *extra = (step_shift > 0) ? nir_ushr_imm(&b, num, step_shift) : num;
                    trips = nir_iadd_imm(&b, nir_bcsel(&b, more, extra, nir_imm_int(&b, 0)), 1);
                } else if ((cmp_op == nir_op_ilt && !break_when_true) ||
                           (cmp_op == nir_op_ige && break_when_true)) {
                    nir_def *more = nir_ilt(&b, init_def, rhs);
                    nir_def *num = nir_iadd_imm(&b, nir_isub(&b, rhs, init_def), static_cast<int64_t>(step_val - 1u));
                    nir_def *extra = (step_shift > 0) ? nir_ushr_imm(&b, num, step_shift) : num;
                    trips = nir_iadd_imm(&b, nir_bcsel(&b, more, extra, nir_imm_int(&b, 0)), 1);
                }
            } else {
                if ((cmp_op == nir_op_ult && !break_when_true) ||
                    (cmp_op == nir_op_uge && break_when_true)) {
                    nir_def *enter = nir_ult(&b, init_def, rhs);
                    nir_def *num = nir_iadd_imm(&b, nir_isub(&b, rhs, init_def), static_cast<int64_t>(step_val - 1u));
                    nir_def *q = (step_shift > 0) ? nir_ushr_imm(&b, num, step_shift) : num;
                    trips = nir_bcsel(&b, enter, q, nir_imm_int(&b, 0));
                } else if ((cmp_op == nir_op_ilt && !break_when_true) ||
                           (cmp_op == nir_op_ige && break_when_true)) {
                    nir_def *enter = nir_ilt(&b, init_def, rhs);
                    nir_def *num = nir_iadd_imm(&b, nir_isub(&b, rhs, init_def), static_cast<int64_t>(step_val - 1u));
                    nir_def *q = (step_shift > 0) ? nir_ushr_imm(&b, num, step_shift) : num;
                    trips = nir_bcsel(&b, enter, q, nir_imm_int(&b, 0));
                }
            }
            if (!trips) continue;

            const uint32_t unroll_shift = (unroll_k == 2u) ? 1u : 2u;
            nir_def *rem_quads = nir_ushr_imm(&b, trips, unroll_shift);
            nir_def *rem_tail = nir_iand_imm(&b, trips, unroll_k - 1u);

            // Convert loop to LCSSA and redirect exit phis before exit_if (dominating exit_if)
            nir_convert_loop_to_lcssa(loop);
            nir_block *hdr_last_blk = nir_cf_node_as_block(nir_cf_node_prev(&exit_if->cf_node));
            nir_block *brk_blk = break_in_then ? nir_if_first_then_block(exit_if) : nir_if_first_else_block(exit_if);

            bool exit_phis_ok = true;
            nir_foreach_phi(ephi, after_blk) {
                if (exec_list_length(&ephi->srcs) != 1) { exit_phis_ok = false; break; }
                nir_phi_src *es = exec_node_data(nir_phi_src, exec_list_get_head(&ephi->srcs), node);
                if (es->pred != brk_blk) { exit_phis_ok = false; break; }
            }
            if (!exit_phis_ok) continue;

            nir_foreach_phi_safe(ephi, after_blk) {
                nir_phi_src *es = exec_node_data(nir_phi_src, exec_list_get_head(&ephi->srcs), node);
                nir_def *eval = es->src.ssa;
                nir_def *ereg = nir_decl_reg(&b, ephi->def.num_components, ephi->def.bit_size, 0);
                b.cursor = nir_after_block(hdr_last_blk);
                nir_store_reg(&b, eval, ereg);
                b.cursor = nir_after_instr(&ephi->instr);
                nir_def_rewrite_uses(&ephi->def, nir_load_reg(&b, ereg));
                nir_instr_remove(&ephi->instr);
            }

            nir_lower_phis_to_regs_block(header_blk, true);
            nir_instr *last_j = nir_block_last_instr(nir_loop_last_block(loop));
            if (last_j && last_j->type == nir_instr_type_jump) {
                nir_instr_remove(last_j);
            }

            // Pluck header (up to exit_if) and body (after exit_if) while leaving exit_if in `loop`
            nir_cf_list lp_header, lp_body;
            nir_cf_extract(&lp_header, nir_before_block(header_blk), nir_before_cf_node(&exit_if->cf_node));
            nir_cf_extract(&lp_body, nir_after_cf_node(&exit_if->cf_node), nir_after_block(nir_loop_last_block(loop)));

            // Build `if (rem_quads != 0) { fast_loop (4x unrolled) }` before `loop`
            b.cursor = nir_before_cf_node(&loop->cf_node);
            nir_def *q_reg = nir_decl_reg(&b, 1, 32, 0);
            nir_store_reg(&b, rem_quads, q_reg);
            nir_if *qguard = nir_push_if(&b, nir_ine_imm(&b, rem_quads, 0));
            nir_loop *fast_loop = nir_push_loop(&b);
            for (int k = 0; k < static_cast<int>(unroll_k); ++k) {
                struct hash_table *remap = _mesa_pointer_hash_table_create(nullptr);
                nir_cf_list_clone_and_reinsert(&lp_header, &fast_loop->cf_node,
                                               nir_after_block(nir_loop_last_block(fast_loop)), remap);
                if (!bottom_tested || !exec_list_is_empty(&lp_body.list)) {
                    nir_cf_list_clone_and_reinsert(&lp_body, &fast_loop->cf_node,
                                                   nir_after_block(nir_loop_last_block(fast_loop)), remap);
                }
                _mesa_hash_table_destroy(remap, nullptr);
            }
            b.cursor = nir_after_block(nir_loop_last_block(fast_loop));
            nir_def *qv = nir_load_reg(&b, q_reg);
            nir_def *qn = nir_iadd_imm(&b, qv, -1);
            nir_store_reg(&b, qn, q_reg);
            nir_if *qexit = nir_push_if(&b, nir_ieq_imm(&b, qn, 0));
            nir_jump(&b, nir_jump_break);
            nir_pop_if(&b, qexit);
            nir_pop_loop(&b, fast_loop);
            nir_pop_if(&b, qguard);

            // Restore original lp_header and lp_body inside `loop` (keeping exit_if intact)
            nir_cf_reinsert(&lp_header, nir_before_cf_node(&exit_if->cf_node));
            nir_cf_reinsert(&lp_body, nir_after_cf_node(&exit_if->cf_node));

            // For bottom-tested loops (which always run >= 1 iter if entered), guard remainder loop
            // with `if (rem_tail != 0)` so multiples of 4 skip the tail entirely. For top-tested loops,
            // leaving the remainder loop unguarded lets its own exit check handle both trips==0 and
            // rem_tail==0 cleanly while keeping any LCSSA exit stores before exit_if valid.
            if (bottom_tested) {
                nir_cf_list tail_wrap;
                nir_cf_extract(&tail_wrap, nir_before_cf_node(&loop->cf_node), nir_after_cf_node(&loop->cf_node));
                b.cursor = nir_after_cf_node(&qguard->cf_node);
                nir_if *tguard = nir_push_if(&b, nir_ine_imm(&b, rem_tail, 0));
                nir_cf_reinsert(&tail_wrap, nir_before_block(nir_if_first_then_block(tguard)));
                nir_pop_if(&b, tguard);
            }

            impl_changed = true;
            any_progress = true;
        }
        if (impl_changed) {
            nir_lower_reg_intrinsics_to_ssa_impl(impl);
            (void)nir_progress(true, impl, nir_metadata_none);
        }
    }
    if (any_progress) {
        nir_opt_copy_prop(nir);
        nir_opt_constant_folding(nir);
        nir_opt_algebraic(nir);
        nir_opt_dce(nir);
        nir_opt_cse(nir);
        nir_opt_dead_cf(nir);
        nir_opt_if(nir, nir_opt_if_optimize_phi_true_false);
        nir_opt_remove_phis(nir);
    }
    return any_progress;
}

bool opt_lower_addr_imul_to_24bit(nir_shader *nir) {
    static const bool s_enable = []() {
        const char *e = std::getenv("NM_AIR_ADDR_IMUL24");
        return !e || !e[0] || e[0] != '0';
    }();
    static const bool s_debug = []() {
        const char *e = std::getenv("NM_AIR_DEBUG_IMUL24");
        return e && e[0] == '1';
    }();
    if (!s_enable || nir->info.stage != MESA_SHADER_COMPUTE) return false;

    std::function<bool(nir_def *, int)> is_known_nonneg_24bit_index = [&](nir_def *d, int depth) -> bool {
        if (!d || depth > 8) return false;
        nir_instr *ins = nir_def_instr(d);
        if (!ins) return false;
        if (ins->type == nir_instr_type_load_const) {
            const nir_load_const_instr *lc = nir_instr_as_load_const(ins);
            return lc->def.bit_size <= 32u && lc->value[0].u32 <= 0x00FFFFFFu;
        }
        if (ins->type == nir_instr_type_intrinsic) {
            switch (nir_instr_as_intrinsic(ins)->intrinsic) {
                case nir_intrinsic_load_workgroup_id:
                case nir_intrinsic_load_local_invocation_id:
                case nir_intrinsic_load_local_invocation_index:
                case nir_intrinsic_load_workgroup_size:
                case nir_intrinsic_load_num_workgroups:
                case nir_intrinsic_load_global_invocation_id:
                case nir_intrinsic_load_subgroup_invocation:
                    return true;
                default:
                    return false;
            }
        }
        if (ins->type == nir_instr_type_alu) {
            const nir_alu_instr *alu = nir_instr_as_alu(ins);
            switch (alu->op) {
                case nir_op_ushr:
                    if (nir_src_is_const(alu->src[1].src)) {
                        const uint32_t sh = nir_src_as_uint(alu->src[1].src) & 31u;
                        if (sh >= 8u) return true;
                    }
                    return false;
                case nir_op_iand:
                    for (unsigned i = 0; i < 2; ++i) {
                        if (nir_src_is_const(alu->src[i].src) &&
                            nir_src_as_uint(alu->src[i].src) <= 0x00FFFFFFu) {
                            return true;
                        }
                    }
                    return false;
                case nir_op_umax:
                case nir_op_umin:
                    return is_known_nonneg_24bit_index(alu->src[0].src.ssa, depth + 1) &&
                           is_known_nonneg_24bit_index(alu->src[1].src.ssa, depth + 1);
                case nir_op_imax:
                    return (nir_src_is_const(alu->src[0].src) && static_cast<int32_t>(nir_src_as_uint(alu->src[0].src)) >= 0) ||
                           (nir_src_is_const(alu->src[1].src) && static_cast<int32_t>(nir_src_as_uint(alu->src[1].src)) >= 0);
                case nir_op_u2u32: {
                    const uint32_t sb = alu->src[0].src.ssa ? alu->src[0].src.ssa->bit_size : 32u;
                    return sb <= 16u;
                }
                default:
                    return false;
            }
        }
        return false;
    };

    auto is_grid_or_local_id = [](nir_def *d, bool &is_wgid, bool &is_wgsize) {
        is_wgid = false;
        is_wgsize = false;
        if (!d) return;
        nir_instr *ins = nir_def_instr(d);
        if (!ins || ins->type != nir_instr_type_intrinsic) return;
        const nir_intrinsic_op op = nir_instr_as_intrinsic(ins)->intrinsic;
        if (op == nir_intrinsic_load_workgroup_id) is_wgid = true;
        else if (op == nir_intrinsic_load_workgroup_size) is_wgsize = true;
    };

    // Prove 0 <= d <= 0x7FFFFF (strictly below 2^23) so that unary negation of such
    // a value or subtraction of two such values stays strictly inside [-8388608, 8388607].
    std::function<bool(nir_def *, int)> is_known_nonneg_u23 = [&](nir_def *d, int depth) -> bool {
        if (!d || d->bit_size != 32u || d->num_components != 1u || depth > 8) return false;
        nir_instr *ins = nir_def_instr(d);
        if (!ins) return false;
        if (ins->type == nir_instr_type_load_const) {
            const nir_load_const_instr *lc = nir_instr_as_load_const(ins);
            return lc->def.bit_size <= 32u && lc->value[0].u32 <= 0x7FFFFFu;
        }
        if (ins->type == nir_instr_type_intrinsic) {
            switch (nir_instr_as_intrinsic(ins)->intrinsic) {
                // Grid/workgroup dimensions on Gen8 are bounded by max_workgroup_count (65535)
                // and max_workgroup_invocations (<= 1024), well below 2^23. Note that
                // global_invocation_id is intentionally excluded (may exceed 2^23).
                case nir_intrinsic_load_workgroup_id:
                case nir_intrinsic_load_local_invocation_id:
                case nir_intrinsic_load_local_invocation_index:
                case nir_intrinsic_load_workgroup_size:
                case nir_intrinsic_load_num_workgroups:
                case nir_intrinsic_load_subgroup_invocation:
                    return true;
                default:
                    return false;
            }
        }
        if (ins->type == nir_instr_type_alu) {
            const nir_alu_instr *alu = nir_instr_as_alu(ins);
            switch (alu->op) {
                case nir_op_ushr:
                    if (nir_src_is_const(alu->src[1].src)) {
                        const uint32_t sh = nir_src_as_uint(alu->src[1].src) & 31u;
                        if (sh >= 9u) return true;
                    }
                    return false;
                case nir_op_iand:
                    for (unsigned i = 0; i < 2; ++i) {
                        if (nir_src_is_const(alu->src[i].src) &&
                            nir_src_as_uint(alu->src[i].src) <= 0x7FFFFFu) {
                            return true;
                        }
                    }
                    return false;
                case nir_op_umin:
                    // Unsigned min(a,b) <= x whenever either operand <= x (and result >= 0).
                    return is_known_nonneg_u23(alu->src[0].src.ssa, depth + 1) ||
                           is_known_nonneg_u23(alu->src[1].src.ssa, depth + 1);
                case nir_op_u2u32: {
                    const uint32_t sb = alu->src[0].src.ssa ? alu->src[0].src.ssa->bit_size : 32u;
                    return sb <= 22u; // zero-extended <= 2^22 - 1
                }
                default:
                    return false;
            }
        }
        return false;
    };

    // Strictly prove value in [-8388608, 8388607] (signed 24-bit range for imul24).
    std::function<bool(nir_def *, int)> is_known_signed_24bit_index = [&](nir_def *d, int depth) -> bool {
        if (!d || d->bit_size != 32u || d->num_components != 1u || depth > 8) return false;
        nir_instr *ins = nir_def_instr(d);
        if (!ins) return false;
        if (ins->type == nir_instr_type_load_const) {
            const nir_load_const_instr *lc = nir_instr_as_load_const(ins);
            if (lc->def.bit_size > 32u) return false;
            const int32_t sv = static_cast<int32_t>(lc->value[0].u32);
            return sv >= -8388608 && sv <= 8388607;
        }
        if (ins->type == nir_instr_type_alu) {
            const nir_alu_instr *alu = nir_instr_as_alu(ins);
            switch (alu->op) {
                case nir_op_u2u32: {
                    const uint32_t sb = alu->src[0].src.ssa ? alu->src[0].src.ssa->bit_size : 32u;
                    return sb <= 22u;
                }
                case nir_op_i2i32: {
                    const uint32_t sb = alu->src[0].src.ssa ? alu->src[0].src.ssa->bit_size : 32u;
                    // Sign-extended <= 23-bit integer lies in [-4194304, 4194303].
                    return sb > 0u && sb <= 23u;
                }
                case nir_op_ineg:
                    return is_known_nonneg_u23(alu->src[0].src.ssa, depth + 1);
                case nir_op_isub:
                    return is_known_nonneg_u23(alu->src[0].src.ssa, depth + 1) &&
                           is_known_nonneg_u23(alu->src[1].src.ssa, depth + 1);
                case nir_op_bcsel:
                    return is_known_signed_24bit_index(alu->src[1].src.ssa, depth + 1) &&
                           is_known_signed_24bit_index(alu->src[2].src.ssa, depth + 1);
                default:
                    break;
            }
        }
        return is_known_nonneg_u23(d, depth);
    };

    auto const_operand_ok_for_24bit = [](nir_def *d, bool &is_pow2_const) -> bool {
        is_pow2_const = false;
        if (!d) return true;
        nir_instr *ins = nir_def_instr(d);
        if (!ins || ins->type != nir_instr_type_load_const) return true;
        const nir_load_const_instr *lc = nir_instr_as_load_const(ins);
        if (lc->def.bit_size > 32u) return false;
        const uint32_t uv = lc->value[0].u32;
        if ((uv != 0u && (uv & (uv - 1u)) == 0u) ||
            (uv != 0u && (uv & 3u) == 0u && uv <= 64u)) {
            is_pow2_const = true;
        }
        const int32_t sv = static_cast<int32_t>(uv);
        return sv >= -8388608 && sv <= 8388607;
    };

    auto is_safe_addr_alu = [](nir_op op) -> bool {
        switch (op) {
            case nir_op_iadd:
            case nir_op_isub:
            case nir_op_imul:
            case nir_op_imul24:
            case nir_op_umul24:
            case nir_op_imad24_ir3:
            case nir_op_umul_high:
            case nir_op_imul_high:
            case nir_op_ishl:
            case nir_op_ishr:
            case nir_op_ushr:
            case nir_op_iand:
            case nir_op_ior:
            case nir_op_imax:
            case nir_op_imin:
            case nir_op_umax:
            case nir_op_umin:
            case nir_op_ineg:
            case nir_op_iabs:
            case nir_op_bcsel:
            case nir_op_mov:
            case nir_op_vec2:
            case nir_op_vec3:
            case nir_op_vec4:
            case nir_op_u2u64:
            case nir_op_i2i64:
            case nir_op_u2u32:
            case nir_op_i2i32:
            case nir_op_u2u16:
            case nir_op_i2i16:
            case nir_op_pack_64_2x32:
            case nir_op_pack_64_2x32_split:
            case nir_op_unpack_64_2x32_split_x:
            case nir_op_unpack_64_2x32_split_y:
            case nir_op_extract_u16:
            case nir_op_extract_i16:
            case nir_op_ilt:
            case nir_op_ige:
            case nir_op_ult:
            case nir_op_uge:
            case nir_op_ieq:
            case nir_op_ine:
            case nir_op_inot:
                return true;
            default:
                return false;
        }
    };

    auto imul_flows_safely_to_addr = [&](nir_def *root) -> bool {
        std::unordered_set<nir_def *> visited;
        std::queue<nir_def *> q;
        visited.insert(root);
        q.push(root);
        bool reached_addr = false;

        while (!q.empty()) {
            nir_def *cur = q.front();
            q.pop();
            nir_foreach_use_including_if(u, cur) {
                if (nir_src_is_if(u)) {
                    continue;
                }
                nir_instr *ins = nir_src_use_instr(u);
                if (!ins) return false;
                if (ins->type == nir_instr_type_intrinsic) {
                    nir_intrinsic_instr *intr = nir_instr_as_intrinsic(ins);
                    switch (intr->intrinsic) {
                        case nir_intrinsic_load_ssbo:
                            if (u == &intr->src[1]) reached_addr = true;
                            else return false;
                            break;
                        case nir_intrinsic_store_ssbo:
                            if (u == &intr->src[2]) reached_addr = true;
                            else return false;
                            break;
                        case nir_intrinsic_load_global:
                        case nir_intrinsic_load_global_2x32:
                            if (u == &intr->src[0]) reached_addr = true;
                            else return false;
                            break;
                        case nir_intrinsic_store_global:
                        case nir_intrinsic_store_global_2x32:
                            if (u == &intr->src[1]) reached_addr = true;
                            else return false;
                            break;
                        case nir_intrinsic_load_shared:
                            if (u == &intr->src[0]) reached_addr = true;
                            else return false;
                            break;
                        case nir_intrinsic_store_shared:
                            if (u == &intr->src[1]) reached_addr = true;
                            else return false;
                            break;
                        case nir_intrinsic_load_ubo:
                        case nir_intrinsic_load_ubo_vec4:
                            if (u == &intr->src[1]) reached_addr = true;
                            else return false;
                            break;
                        case nir_intrinsic_ssbo_atomic:
                        case nir_intrinsic_ssbo_atomic_swap:
                            if (u == &intr->src[1]) reached_addr = true;
                            else return false;
                            break;
                        case nir_intrinsic_image_load:
                        case nir_intrinsic_bindless_image_load:
                        case nir_intrinsic_image_store:
                        case nir_intrinsic_bindless_image_store:
                            if (u == &intr->src[1]) reached_addr = true;
                            else return false;
                            break;
                        default:
                            return false;
                    }
                } else if (ins->type == nir_instr_type_tex) {
                    nir_tex_instr *tex = nir_instr_as_tex(ins);
                    bool coord_only = false;
                    for (unsigned i = 0; i < tex->num_srcs; ++i) {
                        if (u == &tex->src[i].src && tex->src[i].src_type == nir_tex_src_coord) {
                            coord_only = true;
                        }
                    }
                    if (!coord_only) return false;
                    reached_addr = true;
                } else if (ins->type == nir_instr_type_phi) {
                    nir_def *pd = &nir_instr_as_phi(ins)->def;
                    if (visited.insert(pd).second) {
                        if (visited.size() > 160u) return false;
                        q.push(pd);
                    }
                } else if (ins->type == nir_instr_type_alu) {
                    nir_alu_instr *ualu = nir_instr_as_alu(ins);
                    if (!is_safe_addr_alu(ualu->op)) return false;
                    if (visited.insert(&ualu->def).second) {
                        if (visited.size() > 160u) return false;
                        q.push(&ualu->def);
                    }
                } else {
                    return false;
                }
            }
        }
        return reached_addr;
    };

    std::function<unsigned(nir_def *, int)> non_thread_operand_risk_depth = [&](nir_def *d, int depth) -> unsigned {
        if (!d || depth > 8) return 0u;
        nir_instr *ins = nir_def_instr(d);
        if (!ins) return 0u;
        if (ins->type == nir_instr_type_intrinsic) {
            switch (nir_instr_as_intrinsic(ins)->intrinsic) {
                case nir_intrinsic_image_load:
                case nir_intrinsic_bindless_image_load:
                case nir_intrinsic_ssbo_atomic:
                case nir_intrinsic_ssbo_atomic_swap:
                case nir_intrinsic_global_atomic:
                case nir_intrinsic_global_atomic_swap:
                case nir_intrinsic_shared_atomic:
                case nir_intrinsic_shared_atomic_swap:
                    return 2u;
                default:
                    return 0u;
            }
        }
        if (ins->type == nir_instr_type_tex) return 2u;
        if (ins->type == nir_instr_type_alu) {
            const nir_alu_instr *alu = nir_instr_as_alu(ins);
            switch (alu->op) {
                case nir_op_imul:
                case nir_op_imul24:
                case nir_op_umul24:
                case nir_op_imad24_ir3:
                case nir_op_imul_high:
                case nir_op_umul_high: {
                    unsigned m = std::max(
                        non_thread_operand_risk_depth(alu->src[0].src.ssa, depth + 1),
                        non_thread_operand_risk_depth(alu->src[1].src.ssa, depth + 1));
                    return std::min(4u, 1u + m);
                }
                case nir_op_bcsel:
                    return std::max(
                        non_thread_operand_risk_depth(alu->src[1].src.ssa, depth + 1),
                        non_thread_operand_risk_depth(alu->src[2].src.ssa, depth + 1));
                case nir_op_iadd:
                case nir_op_isub:
                case nir_op_ishl:
                case nir_op_ior:
                case nir_op_mov:
                case nir_op_u2u32:
                case nir_op_i2i32:
                case nir_op_ineg:
                case nir_op_iabs: {
                    unsigned m = 0u;
                    const unsigned nsrc = nir_op_infos[alu->op].num_inputs;
                    for (unsigned i = 0; i < nsrc; ++i) {
                        m = std::max(m, non_thread_operand_risk_depth(alu->src[i].src.ssa, depth + 1));
                    }
                    return m;
                }
                default:
                    return 0u;
            }
        }
        return 0u;
    };

    bool any_progress = false;
    unsigned cnt_umul24 = 0u;
    unsigned cnt_imul24 = 0u;

    nir_foreach_function_impl(impl, nir) {
        std::vector<nir_loop *> all_loops;
        collect_loops_in_cf_list(&impl->body, all_loops, false);
        std::unordered_set<nir_block *> loop_headers;
        for (nir_loop *lp : all_loops) {
            loop_headers.insert(nir_loop_first_block(lp));
        }

        auto depends_on_thread_or_loop_iv = [&](nir_def *root) -> bool {
            if (!root) return false;
            std::unordered_set<nir_def *> visited;
            std::queue<nir_def *> q;
            visited.insert(root);
            q.push(root);
            while (!q.empty()) {
                nir_def *cur = q.front();
                q.pop();
                nir_instr *ins = nir_def_instr(cur);
                if (!ins) continue;
                if (ins->type == nir_instr_type_intrinsic) {
                    switch (nir_instr_as_intrinsic(ins)->intrinsic) {
                        case nir_intrinsic_load_workgroup_id:
                        case nir_intrinsic_load_local_invocation_id:
                        case nir_intrinsic_load_local_invocation_index:
                        case nir_intrinsic_load_global_invocation_id:
                        case nir_intrinsic_load_subgroup_invocation:
                            return true;
                        default:
                            break;
                    }
                } else if (ins->type == nir_instr_type_phi) {
                    nir_phi_instr *phi = nir_instr_as_phi(ins);
                    if (loop_headers.count(phi->instr.block) > 0u) {
                        return true;
                    }
                    nir_foreach_phi_src(ps, phi) {
                        if (ps->src.ssa && visited.insert(ps->src.ssa).second) {
                            if (visited.size() <= 64u) q.push(ps->src.ssa);
                        }
                    }
                } else if (ins->type == nir_instr_type_alu) {
                    const nir_alu_instr *alu = nir_instr_as_alu(ins);
                    const unsigned nsrc = nir_op_infos[alu->op].num_inputs;
                    for (unsigned i = 0; i < nsrc; ++i) {
                        nir_def *sd = alu->src[i].src.ssa;
                        if (sd && visited.insert(sd).second) {
                            if (visited.size() <= 64u) q.push(sd);
                        }
                    }
                }
            }
            return false;
        };

        bool impl_changed = false;
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_alu) continue;
                nir_alu_instr *alu = nir_instr_as_alu(instr);
                if (alu->op != nir_op_imul ||
                    alu->def.bit_size != 32u ||
                    alu->def.num_components != 1u) {
                    continue;
                }
                nir_def *s0 = alu->src[0].src.ssa;
                nir_def *s1 = alu->src[1].src.ssa;
                if (!s0 || !s1) continue;

                bool pow2_0 = false, pow2_1 = false;
                if (!const_operand_ok_for_24bit(s0, pow2_0) ||
                    !const_operand_ok_for_24bit(s1, pow2_1)) {
                    continue;
                }
                if (pow2_0 || pow2_1) continue;

                bool wgid0 = false, wgs0 = false;
                bool wgid1 = false, wgs1 = false;
                is_grid_or_local_id(s0, wgid0, wgs0);
                is_grid_or_local_id(s1, wgid1, wgs1);

                // Fast path: only workgroup_id * workgroup_size are provably small unsigned
                // (< 2^24). local_invocation_id is never fast-pathed without range checks.
                if ((wgid0 && wgs1) || (wgid1 && wgs0)) {
                    alu->op = nir_op_umul24;
                    impl_changed = true;
                    any_progress = true;
                    ++cnt_umul24;
                    continue;
                }

                const bool dep0 = depends_on_thread_or_loop_iv(s0);
                const bool dep1 = depends_on_thread_or_loop_iv(s1);
                if (!dep0 && !dep1) {
                    continue;
                }
                if ((!dep0 && non_thread_operand_risk_depth(s0, 0) >= 2u) ||
                    (!dep1 && non_thread_operand_risk_depth(s1, 0) >= 2u)) {
                    continue;
                }

                if (imul_flows_safely_to_addr(&alu->def)) {
                    if (is_known_nonneg_24bit_index(s0, 0) &&
                        is_known_nonneg_24bit_index(s1, 0)) {
                        alu->op = nir_op_umul24;
                        ++cnt_umul24;
                    } else if (is_known_signed_24bit_index(s0, 0) &&
                               is_known_signed_24bit_index(s1, 0)) {
                        alu->op = nir_op_imul24;
                        ++cnt_imul24;
                    } else {
                        // Both operands not proven within range: keep exact 32-bit imul.
                        continue;
                    }
                    impl_changed = true;
                    any_progress = true;
                }
            }
        }
        if (impl_changed) {
            (void)nir_progress(true, impl, nir_metadata_control_flow);
        }
    }
    if (s_debug && any_progress) {
        std::fprintf(stderr, "[NM_AIR_IMUL24] shader=%s umul24=%u imul24=%u\n",
                     (nir->info.name && nir->info.name[0]) ? nir->info.name : "<anon>",
                     cnt_umul24, cnt_imul24);
    }
    return any_progress;
}

bool opt_sink_loop_sfu_into_if(nir_shader *nir) {
    static const bool s_enable = []() {
        const char *e = std::getenv("NM_AIR_SINK_LOOP_SFU");
        return !e || !e[0] || e[0] != '0';
    }();
    static const bool s_debug = []() {
        const char *e = std::getenv("NM_AIR_DEBUG_SINK_SFU");
        return e && e[0] == '1';
    }();
    if (!s_enable || !nir || nir->info.stage != MESA_SHADER_COMPUTE) return false;

    bool any_progress = false;
    uint32_t sunk_count = 0u;

    nir_foreach_function_impl(impl, nir) {
        for (int iter = 0; iter < 16; ++iter) {
            bool iter_changed = false;
            nir_foreach_block(blk, impl) {
                if (!block_is_inside_any_loop(blk)) continue;

                std::vector<nir_instr *> blk_instrs;
                std::unordered_map<nir_instr *, size_t> order_of;
                nir_foreach_instr(ins, blk) {
                    order_of[ins] = blk_instrs.size();
                    blk_instrs.push_back(ins);
                }

                for (size_t i = 0; i < blk_instrs.size(); ++i) {
                    nir_instr *ins = blk_instrs[i];
                    if (ins->type != nir_instr_type_alu) continue;
                    nir_alu_instr *sfu = nir_instr_as_alu(ins);
                    if (sfu->op != nir_op_frsq &&
                        sfu->op != nir_op_frcp &&
                        sfu->op != nir_op_fsqrt) {
                        continue;
                    }
                    if (sfu->def.num_components != 1u) continue;

                    std::unordered_set<nir_instr *> cone_set;
                    std::unordered_set<nir_instr *> bcsel_set;
                    std::vector<nir_alu_instr *> bcsels;
                    std::queue<nir_alu_instr *> q;

                    cone_set.insert(&sfu->instr);
                    q.push(sfu);

                    nir_def *cond_ssa = nullptr;
                    uint8_t cond_swiz = 0u;
                    bool in_true_arm = true;
                    bool ok = true;

                    while (!q.empty() && ok) {
                        nir_alu_instr *cur = q.front();
                        q.pop();
                        nir_foreach_use_including_if(u, &cur->def) {
                            if (nir_src_is_if(u)) {
                                ok = false;
                                break;
                            }
                            nir_instr *uins = nir_src_use_instr(u);
                            if (!uins || uins->block != blk || uins->type != nir_instr_type_alu) {
                                ok = false;
                                break;
                            }
                            nir_alu_instr *ualu = nir_instr_as_alu(uins);
                            if (ualu->op == nir_op_bcsel) {
                                if (u == &ualu->src[0].src) {
                                    ok = false;
                                    break;
                                }
                                const bool arm_true = (u == &ualu->src[1].src);
                                if (!arm_true && u != &ualu->src[2].src) {
                                    ok = false;
                                    break;
                                }
                                nir_def *c = ualu->src[0].src.ssa;
                                const uint8_t csw = ualu->src[0].swizzle[0];
                                if (!c || c->bit_size != 1u) {
                                    ok = false;
                                    break;
                                }
                                if (bcsels.empty()) {
                                    cond_ssa = c;
                                    cond_swiz = csw;
                                    in_true_arm = arm_true;
                                } else if (c != cond_ssa || csw != cond_swiz || arm_true != in_true_arm) {
                                    ok = false;
                                    break;
                                }
                                if (bcsel_set.insert(&ualu->instr).second) {
                                    if (bcsels.size() >= 8u) {
                                        ok = false;
                                        break;
                                    }
                                    bcsels.push_back(ualu);
                                }
                            } else {
                                if (cone_set.insert(&ualu->instr).second) {
                                    if (cone_set.size() > 24u) {
                                        ok = false;
                                        break;
                                    }
                                    q.push(ualu);
                                }
                            }
                        }
                    }

                    if (!ok || bcsels.empty() || !cond_ssa) continue;
                    nir_instr *cond_ins = nir_def_instr(cond_ssa);
                    if (!cond_ins || cone_set.count(cond_ins) || bcsel_set.count(cond_ins)) continue;

                    size_t first_bcsel_idx = blk_instrs.size();
                    size_t last_bcsel_idx = 0u;
                    for (nir_alu_instr *bcs : bcsels) {
                        const size_t bidx = order_of[&bcs->instr];
                        if (bidx < first_bcsel_idx) first_bcsel_idx = bidx;
                        if (bidx > last_bcsel_idx) last_bcsel_idx = bidx;
                    }
                    nir_alu_instr *first_bcsel = nir_instr_as_alu(blk_instrs[first_bcsel_idx]);

                    if (cond_ins->block == blk && order_of[cond_ins] >= first_bcsel_idx) {
                        continue;
                    }

                    // Check SSA dependencies across (first_bcsel_idx, last_bcsel_idx)
                    std::vector<nir_instr *> hoist_list;
                    std::unordered_set<nir_instr *> hoist_set;
                    bool valid_deps = true;
                    for (size_t k = first_bcsel_idx + 1u; k < last_bcsel_idx && valid_deps; ++k) {
                        nir_instr *mid = blk_instrs[k];
                        if (cone_set.count(mid) || bcsel_set.count(mid)) continue;
                        if (mid->type == nir_instr_type_load_const) {
                            hoist_list.push_back(mid);
                            hoist_set.insert(mid);
                            continue;
                        }
                        if (mid->type != nir_instr_type_alu) {
                            valid_deps = false;
                            break;
                        }
                        nir_alu_instr *malu = nir_instr_as_alu(mid);
                        const unsigned nsrc = nir_op_infos[malu->op].num_inputs;
                        for (unsigned si = 0u; si < nsrc; ++si) {
                            nir_def *sd = malu->src[si].src.ssa;
                            nir_instr *sins = nir_def_instr(sd);
                            if (!sins || cone_set.count(sins) || bcsel_set.count(sins)) {
                                valid_deps = false;
                                break;
                            }
                            if (sins->block == blk &&
                                order_of[sins] >= first_bcsel_idx &&
                                !hoist_set.count(sins)) {
                                valid_deps = false;
                                break;
                            }
                        }
                        if (valid_deps) {
                            hoist_list.push_back(mid);
                            hoist_set.insert(mid);
                        }
                    }
                    if (!valid_deps) continue;

                    // Validate all external inputs to cone_set and skip_src of every bcsel
                    for (nir_instr *cins : cone_set) {
                        nir_alu_instr *calu = nir_instr_as_alu(cins);
                        const unsigned nsrc = nir_op_infos[calu->op].num_inputs;
                        for (unsigned si = 0u; si < nsrc; ++si) {
                            nir_instr *sins = nir_def_instr(calu->src[si].src.ssa);
                            if (!sins) { valid_deps = false; break; }
                            if (cone_set.count(sins)) continue;
                            if (bcsel_set.count(sins)) { valid_deps = false; break; }
                            if (sins->block == blk &&
                                order_of[sins] >= first_bcsel_idx &&
                                !hoist_set.count(sins)) {
                                valid_deps = false;
                                break;
                            }
                        }
                        if (!valid_deps) break;
                    }
                    if (!valid_deps) continue;

                    for (nir_alu_instr *bcs : bcsels) {
                        const nir_alu_src &skip_asrc = in_true_arm ? bcs->src[2] : bcs->src[1];
                        const nir_alu_src &taken_asrc = in_true_arm ? bcs->src[1] : bcs->src[2];
                        nir_instr *skip_ins = nir_def_instr(skip_asrc.src.ssa);
                        nir_instr *taken_ins = nir_def_instr(taken_asrc.src.ssa);
                        if (!skip_ins || cone_set.count(skip_ins) || bcsel_set.count(skip_ins)) {
                            valid_deps = false;
                            break;
                        }
                        if (!taken_ins || !cone_set.count(taken_ins)) {
                            valid_deps = false;
                            break;
                        }
                        if (skip_ins->block == blk &&
                            order_of[skip_ins] >= first_bcsel_idx &&
                            !hoist_set.count(skip_ins)) {
                            valid_deps = false;
                            break;
                        }
                    }
                    if (!valid_deps) continue;

                    // Collect cone_set instructions in original block order before cf split
                    std::vector<nir_instr *> ordered_cone;
                    ordered_cone.reserve(cone_set.size());
                    for (nir_instr *bi : blk_instrs) {
                        if (cone_set.count(bi)) ordered_cone.push_back(bi);
                    }

                    // Hoist independent instructions between bcsels before first_bcsel
                    for (nir_instr *hi : hoist_list) {
                        nir_instr_move(nir_before_instr(&first_bcsel->instr), hi);
                    }

                    nir_builder b = nir_builder_at(nir_before_instr(&first_bcsel->instr));
                    nir_def *cond_val = (cond_ssa->num_components == 1u && cond_swiz == 0u)
                                            ? cond_ssa
                                            : nir_channel(&b, cond_ssa, cond_swiz);
                    if (!in_true_arm) {
                        cond_val = nir_inot(&b, cond_val);
                    }
                    nir_if *nif = nir_push_if(&b, cond_val);
                    nir_block *then_blk = nir_if_first_then_block(nif);
                    nir_block *else_blk = nir_if_first_else_block(nif);

                    for (nir_instr *ci : ordered_cone) {
                        nir_instr_move(nir_after_block(then_blk), ci);
                    }
                    nir_pop_if(&b, nif);

                    nir_block *after_blk = nir_cf_node_as_block(nir_cf_node_next(&nif->cf_node));
                    auto materialize_src = [&](nir_block *target_blk, const nir_alu_src &asrc, unsigned nc) -> nir_def * {
                        bool identity_swiz = (asrc.src.ssa->num_components == nc);
                        if (identity_swiz) {
                            for (unsigned c = 0u; c < nc; ++c) {
                                if (asrc.swizzle[c] != c) {
                                    identity_swiz = false;
                                    break;
                                }
                            }
                        }
                        if (identity_swiz) return asrc.src.ssa;
                        b.cursor = nir_after_block(target_blk);
                        unsigned swiz[16]{};
                        for (unsigned c = 0u; c < nc; ++c) swiz[c] = asrc.swizzle[c];
                        return nir_swizzle(&b, asrc.src.ssa, swiz, nc);
                    };

                    for (nir_alu_instr *bcs : bcsels) {
                        const unsigned nc = bcs->def.num_components;
                        const unsigned bs = bcs->def.bit_size;
                        const nir_alu_src &taken_src = in_true_arm ? bcs->src[1] : bcs->src[2];
                        const nir_alu_src &skip_src = in_true_arm ? bcs->src[2] : bcs->src[1];
                        nir_def *v_taken = materialize_src(then_blk, taken_src, nc);
                        nir_def *v_skip = materialize_src(else_blk, skip_src, nc);

                        nir_phi_instr *phi = nir_phi_instr_create(nir);
                        nir_def_init(&phi->instr, &phi->def, nc, bs);
                        nir_phi_instr_add_src(phi, then_blk, v_taken);
                        nir_phi_instr_add_src(phi, else_blk, v_skip);
                        b.cursor = nir_before_block(after_blk);
                        nir_builder_instr_insert(&b, &phi->instr);

                        nir_def_rewrite_uses(&bcs->def, &phi->def);
                        nir_instr_remove(&bcs->instr);
                    }

                    ++sunk_count;
                    any_progress = true;
                    iter_changed = true;
                    (void)nir_progress(true, impl, nir_metadata_none);
                    break;
                }
                if (iter_changed) break;
            }
            if (!iter_changed) break;
        }
    }

    if (s_debug && sunk_count > 0u) {
        std::fprintf(stderr, "[NM_AIR_SINK_SFU] shader=%s sunk=%u\n",
                     (nir->info.name && nir->info.name[0]) ? nir->info.name : "?",
                     sunk_count);
    }
    return any_progress;
}


void narrow_readonly_buffer_bindings(nir_shader *nir, LoweredReflectionMeta &meta) {
    static const bool s_enable = []() {
        const char *e = std::getenv("NM_AIR_NARROW_RW_BINDINGS");
        return !e || !e[0] || e[0] != '0';
    }();
    if (!s_enable || !nir) return;

    // Conservative bailout if argument buffers or aliased desc_slot != metal_index device buffers exist.
    for (const auto &b : meta.bindings) {
        if (b.kind == A830_AIR_BIND_ARGUMENT_BUFFER) return;
        if (b.kind == A830_AIR_BIND_BUFFER_DEVICE && b.metal_index != b.desc_slot) return;
    }

    bool has_unknown_write = false;
    uint64_t written_slots = 0ULL;

    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                const nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                switch (intr->intrinsic) {
                    case nir_intrinsic_store_ssbo: {
                        uint32_t slot = 0u;
                        if (extract_const_ssbo_slot(intr->src[1], slot)) {
                            written_slots |= (1ULL << slot);
                        } else {
                            has_unknown_write = true;
                        }
                        break;
                    }
                    case nir_intrinsic_ssbo_atomic:
                    case nir_intrinsic_ssbo_atomic_swap: {
                        uint32_t slot = 0u;
                        if (extract_const_ssbo_slot(intr->src[0], slot)) {
                            written_slots |= (1ULL << slot);
                        } else {
                            has_unknown_write = true;
                        }
                        break;
                    }
                    case nir_intrinsic_store_global: {
                        uint32_t va_slot = 0u;
                        if (try_extract_va_table_slot(intr->src[1].ssa, va_slot)) {
                            written_slots |= (1ULL << va_slot);
                        } else {
                            has_unknown_write = true;
                        }
                        break;
                    }
                    case nir_intrinsic_store_global_2x32:
                    case nir_intrinsic_global_atomic:
                    case nir_intrinsic_global_atomic_swap:
                        has_unknown_write = true;
                        break;
                    default:
                        break;
                }
                if (has_unknown_write) return;
            }
        }
    }

    for (auto &b : meta.bindings) {
        if (b.kind == A830_AIR_BIND_BUFFER_DEVICE &&
            (b.access & A830_AIR_ACCESS_WRITE) != 0u &&
            b.desc_slot < 64u &&
            (written_slots & (1ULL << b.desc_slot)) == 0ULL) {
            b.access &= ~static_cast<uint32_t>(A830_AIR_ACCESS_WRITE);
        }
    }
}

void promote_const_offset_ro_ssbo_to_ubo(nir_shader *nir, LoweredReflectionMeta &meta) {
    static const bool s_enable = []() {
        const char *e = std::getenv("NM_AIR_PROMOTE_RO_SSBO_TO_UBO");
        // Default OFF: const device buffers only guarantee 4B VA alignment, whereas
        // hardware UBO (ldc) requires 16B VA alignment (opt in via =1 explicitly).
        return e && e[0] == '1';
    }();
    if (!s_enable || !nir || nir->info.stage != MESA_SHADER_COMPUTE) return;

    uint64_t seen_slots = 0ULL;
    uint64_t candidate_slots = 0ULL;
    uint64_t disqualified_slots = 0ULL;

    for (const auto &b : meta.bindings) {
        if (b.kind == A830_AIR_BIND_ARGUMENT_BUFFER) {
            if (b.metal_index < 31u) {
                disqualified_slots |= (1ULL << b.metal_index);
                continue;
            }
            return;
        }
        const bool is_buf = (b.kind == A830_AIR_BIND_BUFFER_DEVICE ||
                             b.kind == A830_AIR_BIND_BUFFER_CONSTANT ||
                             b.kind == A830_AIR_BIND_VISIBLE_FN_TABLE);
        if (!is_buf) continue;
        if (b.metal_index < 31u) {
            const uint64_t bit = (1ULL << b.metal_index);
            if (seen_slots & bit) {
                disqualified_slots |= bit;
                candidate_slots &= ~bit;
                continue;
            }
            seen_slots |= bit;
            if (b.kind == A830_AIR_BIND_BUFFER_DEVICE &&
                b.metal_index == b.desc_slot &&
                (b.access & A830_AIR_ACCESS_WRITE) == 0u) {
                candidate_slots |= bit;
            } else {
                disqualified_slots |= bit;
            }
        }
    }
    if (candidate_slots == 0ULL) return;

    uint32_t load_count[31]{};
    uint32_t max_end[31]{};

    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                const nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                switch (intr->intrinsic) {
                    case nir_intrinsic_store_ssbo: {
                        uint32_t slot = 0u;
                        if (!extract_const_ssbo_slot(intr->src[1], slot)) return;
                        if (slot < 31u) disqualified_slots |= (1ULL << slot);
                        break;
                    }
                    case nir_intrinsic_ssbo_atomic:
                    case nir_intrinsic_ssbo_atomic_swap:
                    case nir_intrinsic_get_ssbo_size: {
                        uint32_t slot = 0u;
                        if (!extract_const_ssbo_slot(intr->src[0], slot)) return;
                        if (slot < 31u) disqualified_slots |= (1ULL << slot);
                        break;
                    }
                    case nir_intrinsic_store_global: {
                        uint32_t va_slot = 0u;
                        if (!try_extract_va_table_slot(intr->src[1].ssa, va_slot)) return;
                        if (va_slot < 31u) disqualified_slots |= (1ULL << va_slot);
                        break;
                    }
                    case nir_intrinsic_store_global_2x32:
                    case nir_intrinsic_global_atomic:
                    case nir_intrinsic_global_atomic_swap:
                        return;
                    case nir_intrinsic_load_ubo: {
                        uint32_t slot = 0u;
                        if (extract_const_ssbo_slot(intr->src[0], slot) && slot == 31u) {
                            if (!nir_src_is_const(intr->src[1])) return;
                            const uint64_t bo = nir_src_as_uint(intr->src[1]);
                            if ((bo & 7ULL) != 0ULL || (bo / 8ULL) >= 31ULL) return;
                            disqualified_slots |= (1ULL << (bo / 8ULL));
                        }
                        break;
                    }
                    case nir_intrinsic_load_ssbo: {
                        uint32_t slot = 0u;
                        if (!extract_const_ssbo_slot(intr->src[0], slot)) return;
                        if (slot >= 31u) break;
                        if (!nir_src_is_const(intr->src[1])) {
                            disqualified_slots |= (1ULL << slot);
                            break;
                        }
                        const uint64_t off = nir_src_as_uint(intr->src[1]);
                        const uint64_t nc = static_cast<uint64_t>(intr->def.num_components);
                        const uint64_t end = off + nc * 4ULL;
                        if ((off & 3ULL) != 0ULL ||
                            intr->def.bit_size != 32u ||
                            nc < 1ULL || nc > 4ULL ||
                            end > 4096ULL) {
                            disqualified_slots |= (1ULL << slot);
                            break;
                        }
                        load_count[slot]++;
                        if (static_cast<uint32_t>(end) > max_end[slot]) {
                            max_end[slot] = static_cast<uint32_t>(end);
                        }
                        break;
                    }
                    default:
                        break;
                }
            }
        }
    }

    uint64_t promote_mask = candidate_slots & ~disqualified_slots;
    for (uint32_t s = 0u; s < 31u; ++s) {
        if ((promote_mask & (1ULL << s)) != 0ULL && load_count[s] == 0u) {
            promote_mask &= ~(1ULL << s);
        }
    }
    if (promote_mask == 0ULL) return;

    bool changed = false;
    nir_foreach_function_impl(impl, nir) {
        bool impl_changed = false;
        nir_foreach_block(block, impl) {
            nir_foreach_instr_safe(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                if (intr->intrinsic != nir_intrinsic_load_ssbo) continue;
                uint32_t slot = 0u;
                if (!extract_const_ssbo_slot(intr->src[0], slot) || slot >= 31u) continue;
                if ((promote_mask & (1ULL << slot)) == 0ULL) continue;

                uint32_t range = (max_end[slot] + 15u) & ~15u;
                if (range < 16u) range = 16u;
                if (range > 4096u) range = 4096u;

                nir_intrinsic_instr *ubo = nir_intrinsic_instr_create(nir, nir_intrinsic_load_ubo);
                ubo->num_components = intr->def.num_components;
                nir_def_init(&ubo->instr, &ubo->def, intr->def.num_components, 32);
                ubo->src[0] = nir_src_for_ssa(intr->src[0].ssa);
                ubo->src[1] = nir_src_for_ssa(intr->src[1].ssa);
                nir_intrinsic_set_align_mul(ubo, 4u);
                nir_intrinsic_set_align_offset(ubo, 0u);
                nir_intrinsic_set_range_base(ubo, 0u);
                nir_intrinsic_set_range(ubo, range);
                nir_instr_insert_before(&intr->instr, &ubo->instr);
                nir_def_rewrite_uses(&intr->def, &ubo->def);
                nir_instr_remove(&intr->instr);
                changed = true;
                impl_changed = true;
            }
        }
        if (impl_changed) {
            (void)nir_progress(true, impl, nir_metadata_control_flow);
        }
    }

    if (changed) {
        for (auto &b : meta.bindings) {
            if (b.kind == A830_AIR_BIND_BUFFER_DEVICE &&
                b.metal_index < 31u &&
                (promote_mask & (1ULL << b.metal_index)) != 0ULL) {
                uint32_t range = (max_end[b.metal_index] + 15u) & ~15u;
                if (range < 16u) range = 16u;
                if (range > 4096u) range = 4096u;
                b.kind = A830_AIR_BIND_BUFFER_CONSTANT;
                b.access &= ~static_cast<uint32_t>(A830_AIR_ACCESS_WRITE);
                if (b.buffer_size == 0u) {
                    b.buffer_size = range;
                }
            }
        }
        nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
    }
}

