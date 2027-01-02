// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "air_to_nir_internal.hpp"

namespace a830::air {

#ifdef A830_AIR_HAS_MESA


bool AirToNirLowerer::lower_intrinsic_call(const std::string &name,
                          const AirInst &inst,
                          const std::vector<AirVal> &args,
                          AirVal &out) {
    out.type_id = inst.type_id;

    // No-op LLVM metadata/lifetime/hint intrinsics
    if (starts_with(name, "llvm.lifetime.") || starts_with(name, "llvm.dbg.") ||
        starts_with(name, "llvm.assume") || starts_with(name, "llvm.experimental.noalias") ||
        starts_with(name, "air.alias")) {
        return true;
    }

    // Function constant predicates
    if (name == "air.is_function_constant_defined") {
        if (args.empty() || !args[0].is_ptr || args[0].ptr.kind != PtrKind::FuncConstGlobal) {
            out.ssa = nir_imm_false(&b_);
            return true;
        }
        const bool defined = cur_func_constants_->find(args[0].ptr.fc_index) != cur_func_constants_->end();
        out.ssa = nir_imm_bool(&b_, defined);
        return true;
    }
    if (starts_with(name, "air.normalize_function_constant_predicate")) {
        if (!args.empty() && args[0].ssa) {
            nir_def *nz = (args[0].ssa->bit_size == 1u)
                              ? args[0].ssa
                              : nir_ine_imm(&b_, args[0].ssa, 0);
            uint32_t nc = 1, bs = args[0].ssa->bit_size;
            bool fp = false;
            get_vec_info(inst.type_id, nc, bs, fp);
            out.ssa = (bs == 1u) ? nz : nir_b2iN(&b_, nz, bs);
            return true;
        }
    }
    if (name == "air.get_read_sampler") {
        out.is_ptr = true;
        out.ptr.kind = PtrKind::Sampler;
        out.ptr.metal_index = 0;
        out.ptr.desc_slot = 160u;
        return true;
    }

    // Memory intrinsics: llvm.memcpy / llvm.memmove / llvm.memset (constant size)
    if ((starts_with(name, "llvm.memcpy.") || starts_with(name, "llvm.memmove.")) &&
        args.size() >= 3 && args[0].is_ptr && args[1].is_ptr) {
        const AirConstant *len_c = cur_mod_->lookup_constant(cur_fn_, inst.operands[2]);
        if (!len_c || len_c->kind != ValueKind::ConstInt || len_c->int_val > 4096) {
            return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC, name + " with non-constant or >4KB length");
        }
        uint32_t i32_tid = 0;
        for (uint32_t t = 0; t < cur_mod_->types.size(); ++t) {
            if (cur_mod_->types[t].kind == TypeKind::Integer && cur_mod_->types[t].bit_width == 32) { i32_tid = t; break; }
        }
        uint32_t i8_tid = 0;
        for (uint32_t t = 0; t < cur_mod_->types.size(); ++t) {
            if (cur_mod_->types[t].kind == TypeKind::Integer && cur_mod_->types[t].bit_width == 8) { i8_tid = t; break; }
        }
        auto add_off = [&](nir_def *base, uint32_t o) -> nir_def * {
            if (!base) return nir_imm_int(&b_, static_cast<int>(o));
            return (o > 0) ? nir_iadd_imm(&b_, base, static_cast<int>(o)) : base;
        };
        const uint32_t nbytes = static_cast<uint32_t>(len_c->int_val);
        const PointerRef &dst_p = args[0].ptr;
        const PointerRef &src_p = args[1].ptr;

        // Handle copying opaque resource handles (array<texture2d/sampler/buffer, N>, Texture, Sampler)
        // into LocalAlloca without erroneously attempting scalar i32 loads from PtrKind::Texture!
        if (dst_p.kind == PtrKind::LocalAlloca && dst_p.local_var &&
            (src_p.kind == PtrKind::Texture || src_p.kind == PtrKind::Sampler || src_p.is_resource_array_ptr)) {
            for (uint32_t off = 0; off + 8u <= nbytes; off += 8u) {
                AirVal ev{};
                ev.is_ptr = true;
                if (src_p.is_resource_array_ptr) {
                    nir_def *soff = add_off(src_p.byte_offset, off);
                    ev.ptr = resolve_resource_array_ptr_load(src_p, soff, 0u);
                } else {
                    ev.ptr = src_p;
                    ev.ptr.byte_offset = nir_imm_int(&b_, 0);
                }
                PointerRef dp = dst_p;
                dp.byte_offset = add_off(dp.byte_offset, off);
                if (!lower_store(dp, ev, 8)) return false;
            }
            return true;
        }

        // Preserve tracked pointer slots when copying from LocalAlloca or ArgumentBuffer into LocalAlloca.
        if (dst_p.kind == PtrKind::LocalAlloca && dst_p.local_var &&
            src_p.kind == PtrKind::LocalAlloca && src_p.local_var) {
            nir_def *soff = src_p.byte_offset ? src_p.byte_offset : nir_imm_int(&b_, 0);
            uint64_t sbo = 0;
            if (eval_const_u64(soff, sbo)) {
                if (auto vit = local_alloca_ptrs_.find(src_p.local_var); vit != local_alloca_ptrs_.end()) {
                    std::vector<std::pair<uint64_t, LocalPtrSlot>> to_copy;
                    for (const auto &[slot_off, lps] : vit->second) {
                        if (slot_off >= sbo && slot_off < sbo + nbytes && !lps.bases.empty()) {
                            to_copy.push_back({slot_off - sbo, lps});
                        }
                    }
                    for (const auto &[rel_off, lps] : to_copy) {
                        AirVal ev{};
                        ev.is_ptr = true;
                        ev.ptr = load_local_ptr_slot(lps, 0u);
                        PointerRef dp = dst_p;
                        dp.byte_offset = add_off(dp.byte_offset, static_cast<uint32_t>(rel_off));
                        if (!lower_store(dp, ev, 8)) return false;
                    }
                }
            }
        } else if (!opts_.tier2_argbuf && dst_p.kind == PtrKind::LocalAlloca && dst_p.local_var &&
                   src_p.kind == PtrKind::ArgumentBuffer && src_p.argbuf_fields) {
            nir_def *soff = src_p.byte_offset ? src_p.byte_offset : nir_imm_int(&b_, 0);
            uint64_t sbo = 0;
            if (eval_const_u64(soff, sbo)) {
                for (const auto &f : *src_p.argbuf_fields) {
                    if (f.kind == AirArgKind::Unknown) continue;
                    const uint32_t min_span = std::max(1u, f.array_length) * 8u;
                    const uint32_t span = std::max(min_span, f.byte_size);
                    for (uint32_t foff = f.byte_offset; foff + 8u <= f.byte_offset + span; foff += 8u) {
                        if (foff >= sbo && foff < sbo + nbytes) {
                            PointerRef resolved;
                            if (resolve_argbuf_ptr_field(src_p, foff, 0u, resolved, true)) {
                                AirVal ev{};
                                ev.is_ptr = true;
                                ev.ptr = std::move(resolved);
                                PointerRef dp = dst_p;
                                dp.byte_offset = add_off(dp.byte_offset, static_cast<uint32_t>(foff - sbo));
                                if (!lower_store(dp, ev, 8)) return false;
                            }
                        }
                    }
                }
            }
        }

        uint32_t off = 0;
        while (off + 4 <= nbytes) {
            PointerRef dp = args[0].ptr; dp.byte_offset = add_off(dp.byte_offset, off);
            PointerRef sp = args[1].ptr; sp.byte_offset = add_off(sp.byte_offset, off);
            AirVal tmp;
            if (!lower_load(sp, i32_tid, 4, tmp) || !lower_store(dp, tmp, 4)) return false;
            off += 4;
        }
        while (off < nbytes) {
            PointerRef dp = args[0].ptr; dp.byte_offset = add_off(dp.byte_offset, off);
            PointerRef sp = args[1].ptr; sp.byte_offset = add_off(sp.byte_offset, off);
            AirVal tmp;
            if (!lower_load(sp, i8_tid, 1, tmp) || !lower_store(dp, tmp, 1)) return false;
            off += 1;
        }
        return true;
    }
    if (starts_with(name, "llvm.memset.") && args.size() >= 3 && args[0].is_ptr && args[1].ssa) {
        const AirConstant *len_c = cur_mod_->lookup_constant(cur_fn_, inst.operands[2]);
        if (!len_c || len_c->kind != ValueKind::ConstInt || len_c->int_val > 4096) {
            return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC, name + " with non-constant or >4KB length");
        }
        uint32_t i8_tid = 0;
        for (uint32_t t = 0; t < cur_mod_->types.size(); ++t) {
            if (cur_mod_->types[t].kind == TypeKind::Integer && cur_mod_->types[t].bit_width == 8) { i8_tid = t; break; }
        }
        AirVal bv; bv.type_id = i8_tid; bv.ssa = args[1].ssa;
        for (uint32_t off = 0; off < static_cast<uint32_t>(len_c->int_val); ++off) {
            PointerRef dp = args[0].ptr;
            dp.byte_offset = dp.byte_offset
                                 ? (off ? nir_iadd_imm(&b_, dp.byte_offset, static_cast<int>(off)) : dp.byte_offset)
                                 : nir_imm_int(&b_, static_cast<int>(off));
            if (!lower_store(dp, bv, 1)) return false;
        }
        return true;
    }

    // Discard / derivatives (fragment)
    if (name == "air.discard_fragment") {
        meta_.uses_discard = true;
        nir_demote(&b_);
        return true;
    }
    // Mesa ir3 hardcodes cat5.type = TYPE_F32 for DSX/DSY/DSXPP/DSYPP instructions;
    // widen FP16 inputs to FP32 before taking derivatives and narrow back.
    // Metal Shading Language §6.14 dfdx/dfdy/fwidth are 2x2 quad derivatives (identical to
    // Vulkan OpDPdx/OpDPdy -> single-pass Adreno `dsx`/`dsy`). Using ddx_fine/ddy_fine forces
    // two-pass `dsxpp.1` + `dsxpp.1.p` per axis (4x cat5 TP ops per fwidth!), saturating TPL1
    // on macOS 27.3 Liquid Glass rounded-rect SDF shaders.
    const bool derivative_x = starts_with(name, "air.dfdx.") || starts_with(name, "air.fast_dfdx.");
    const bool derivative_y = starts_with(name, "air.dfdy.") || starts_with(name, "air.fast_dfdy.");
    if ((derivative_x || derivative_y || starts_with(name, "air.fwidth.")) &&
        !args.empty() && args[0].ssa) {
        static const bool s_force_fine_deriv = []() {
            const char *e = std::getenv("NM_AIR_FORCE_FINE_DERIV");
            return e && e[0] != '\0' && e[0] != '0';
        }();
        nir_def *value = args[0].ssa;
        const bool widen_f16 = (value->bit_size == 16);
        nir_def *src = widen_f16 ? nir_f2f32(&b_, value) : value;
        const bool fine = s_force_fine_deriv && (entry_.stage == AirStage::Fragment);
        nir_def *deriv = nullptr;
        if (derivative_x) {
            deriv = fine ? nir_ddx_fine(&b_, src) : nir_ddx(&b_, src);
        } else if (derivative_y) {
            deriv = fine ? nir_ddy_fine(&b_, src) : nir_ddy(&b_, src);
        } else {
            nir_def *dx = fine ? nir_ddx_fine(&b_, src) : nir_ddx(&b_, src);
            nir_def *dy = fine ? nir_ddy_fine(&b_, src) : nir_ddy(&b_, src);
            deriv = nir_fadd(&b_, nir_fabs(&b_, dx), nir_fabs(&b_, dy));
        }
        out.ssa = widen_f16 ? nir_f2f16(&b_, deriv) : deriv;
        return true;
    }

    // Workgroup / SIMD barriers
    // Metal AIR ABI: air.wg.barrier(i32 %flags, i32 %scope)
    //   flags: bit 0 = mem_device (1), bit 1 = mem_threadgroup (2),
    //          bit 2 = mem_texture (4), bit 3 = mem_threadgroup_imageblock (8).
    // Narrowing memory_modes when %flags is compile-time constant avoids emitting
    // heavyweight global `fence.g.l.r.w` inside threadgroup-only loops (e.g. tiled GEMM/conv).
    if (name == "air.wg.barrier" || name == "air.simdgroup.barrier") {
        struct _nir_barrier_indices idx{};
        const bool is_simd = (name == "air.simdgroup.barrier");
        if (is_simd) meta_.uses_subgroups = true;
        idx.execution_scope = is_simd ? SCOPE_SUBGROUP : SCOPE_WORKGROUP;
        idx.memory_scope = is_simd ? SCOPE_SUBGROUP : SCOPE_WORKGROUP;
        uint64_t mem_flags = 0;
        bool flags_known = (args.size() >= 1 && args[0].ssa && eval_const_u64(args[0].ssa, mem_flags));
        if (flags_known && (mem_flags & ~0xFULL) == 0ULL) {
            uint32_t modes = 0u;
            if (mem_flags & 1ULL) modes |= (nir_var_mem_ssbo | nir_var_mem_global);
            if (mem_flags & 2ULL) modes |= nir_var_mem_shared;
            if (mem_flags & 4ULL) modes |= nir_var_image;
            if (mem_flags & 8ULL) modes |= nir_var_mem_shared;
            idx.memory_modes = static_cast<nir_variable_mode>(modes);
            idx.memory_semantics = (modes != 0u)
                ? static_cast<nir_memory_semantics>(NIR_MEMORY_ACQ_REL)
                : static_cast<nir_memory_semantics>(0);
        } else {
            idx.memory_semantics = static_cast<nir_memory_semantics>(NIR_MEMORY_ACQ_REL);
            idx.memory_modes = static_cast<nir_variable_mode>(nir_var_mem_shared | nir_var_mem_ssbo | nir_var_image);
        }
        _nir_build_barrier(&b_, idx);
        return true;
    }

    // Compute explicit imageblock<T, layout_explicit> intrinsics (SLM-backed via UBO slot 31)
    // vaTbl[96..99] at bytes 384..399 carry { ib_base, ib_width, ib_height, ib_data_size }.
    auto load_imgblk_param_u32 = [&](uint32_t slot_off_bytes, uint32_t non_bindless_fallback) -> nir_def * {
        if (opts_.bindless) {
            uses_buffer_va_table_ = true;
            meta_.uses_bindless = true;
            nir_def *tbl = make_bindless_handle(stage_desc_set(), 31u);
            nir_def *off = nir_imm_int(&b_, static_cast<int>(slot_off_bytes));
            struct _nir_load_ubo_indices uidx{};
            uidx.access = static_cast<enum gl_access_qualifier>(
                ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE);
            uidx.align_mul = 4u;
            uidx.align_offset = 0u;
            uidx.range_base = 0u;
            uidx.range = 400u;
            return _nir_build_load_ubo(&b_, 1, 32, tbl, off, uidx);
        }
        return nir_imm_int(&b_, static_cast<int>(non_bindless_fallback));
    };

    if (name == "air.get_imageblock_width" || starts_with(name, "air.get_imageblock_width.") ||
        name == "air.get_imageblock_height" || starts_with(name, "air.get_imageblock_height.")) {
        if (!has_imageblock_) {
            return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC, "intrinsic: " + name + " without an air.imageblock input");
        }
        const bool is_w = starts_with(name, "air.get_imageblock_width");
        const uint32_t fb = is_w
            ? (meta_.local_size[0] ? meta_.local_size[0] : 16u)
            : (meta_.local_size[1] ? meta_.local_size[1] : 16u);
        nir_def *dim32 = load_imgblk_param_u32(is_w ? 388u : 392u, fb);
        uint32_t ret_bs = 32u;
        if (inst.type_id < cur_mod_->types.size() && cur_mod_->types[inst.type_id].kind == TypeKind::Integer) {
            ret_bs = cur_mod_->types[inst.type_id].bit_width;
        }
        out.ssa = (ret_bs == 16u) ? nir_u2u16(&b_, dim32) : dim32;
        return true;
    }

    if (name == "air.imageblock_data" || starts_with(name, "air.imageblock_data.")) {
        if (!has_imageblock_) {
            return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC, "intrinsic: air.imageblock_data without an air.imageblock input");
        }
        nir_def *coord = nullptr;
        if (args.size() >= 2 && args[0].is_ptr && args[0].ptr.kind == PtrKind::Imageblock && args[1].ssa) {
            coord = args[1].ssa;
        } else if (!args.empty() && args[0].ssa) {
            coord = args[0].ssa;
        } else if (args.size() >= 2 && args[1].ssa) {
            coord = args[1].ssa;
        }
        if (!coord) {
            return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC, "intrinsic: air.imageblock_data without a coordinate");
        }
        if (coord->num_components < 2u) {
            return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC, "intrinsic: air.imageblock_data requires a 2D coordinate");
        }
        nir_def *cx = as_u32(nir_channel(&b_, coord, 0));
        nir_def *cy = as_u32(nir_channel(&b_, coord, 1));
        nir_def *ib_base = load_imgblk_param_u32(384u, (b_.shader->info.shared_size + 15u) & ~15u);
        nir_def *ib_w    = load_imgblk_param_u32(388u, meta_.local_size[0] ? meta_.local_size[0] : 16u);
        nir_def *pix_idx = nir_iadd(&b_, nir_imul(&b_, cy, ib_w), cx);
        nir_def *pix_off = nir_imul_imm(&b_, pix_idx, static_cast<int>(imgblk_data_size_));
        nir_def *byte_off = nir_iadd(&b_, ib_base, pix_off);

        uint32_t ret_pointee_tid = 0u;
        if (inst.type_id < cur_mod_->types.size() &&
            cur_mod_->types[inst.type_id].kind == TypeKind::Pointer &&
            !cur_mod_->types[inst.type_id].is_opaque_ptr) {
            ret_pointee_tid = cur_mod_->types[inst.type_id].elem_type;
        }
        out.is_ptr = true;
        out.ptr = PointerRef{};
        out.ptr.kind = PtrKind::ThreadgroupBuffer;
        out.ptr.address_space = 3u;
        out.ptr.access = A830_AIR_ACCESS_READ | A830_AIR_ACCESS_WRITE;
        out.ptr.pointee_tid = ret_pointee_tid;
        out.ptr.shared_base = 0u;
        out.ptr.dyn_shared_base = nullptr;
        out.ptr.byte_offset = byte_off;
        meta_.uses_shared_mem = true;
        return true;
    }

    if (starts_with(name, "air.write_imageblock_slice_to_texture_2d")) {
        if (!has_imageblock_) {
            return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC, "intrinsic: " + name + " without an air.imageblock input");
        }
        const bool is_array = starts_with(name, "air.write_imageblock_slice_to_texture_2d_array");
        const size_t min_args = is_array ? 8u : 7u;
        if (args.size() < min_args) {
            return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC,
                        "intrinsic: " + name + " expected at least " + std::to_string(min_args) + " args");
        }
        AirVal tex_arg = args[0];
        while (tex_arg.is_agg && tex_arg.agg.size() == 1u) {
            tex_arg = tex_arg.agg[0];
        }
        if (!tex_arg.is_ptr) {
            return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC, "intrinsic: " + name + " arg 0 is not a texture (non-ptr)");
        }
        if (tex_arg.ptr.kind == PtrKind::PredicatedOff ||
            (tex_arg.ptr.kind == PtrKind::Texture && tex_arg.ptr.is_null_tex && !tex_arg.ptr.null_tex_cond)) {
            return true;
        }
        if (tex_arg.ptr.kind == PtrKind::Selected && tex_arg.ptr.sel_true && tex_arg.ptr.sel_false) {
            const auto is_valid_tex = [](const PointerRef &p) -> bool {
                if (p.kind == PtrKind::Invalid || p.kind == PtrKind::PredicatedOff) return false;
                if (p.kind == PtrKind::Texture && p.is_null_tex) return false;
                return true;
            };
            bool bv = false;
            if (tex_arg.ptr.sel_cond && eval_const_bool(tex_arg.ptr.sel_cond, bv)) {
                std::vector<AirVal> next_args = args;
                next_args[0] = tex_arg;
                next_args[0].ptr = bv ? *tex_arg.ptr.sel_true : *tex_arg.ptr.sel_false;
                return lower_intrinsic_call(name, inst, next_args, out);
            }
            const bool t_valid = is_valid_tex(*tex_arg.ptr.sel_true);
            const bool f_valid = is_valid_tex(*tex_arg.ptr.sel_false);
            if (t_valid && !f_valid) {
                std::vector<AirVal> next_args = args;
                next_args[0] = tex_arg;
                next_args[0].ptr = *tex_arg.ptr.sel_true;
                return lower_intrinsic_call(name, inst, next_args, out);
            }
            if (!t_valid && f_valid) {
                std::vector<AirVal> next_args = args;
                next_args[0] = tex_arg;
                next_args[0].ptr = *tex_arg.ptr.sel_false;
                return lower_intrinsic_call(name, inst, next_args, out);
            }
            if (!tex_arg.ptr.sel_cond) {
                return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC,
                            "intrinsic: " + name + " selected texture missing condition");
            }
            std::vector<AirVal> args_t = args;
            std::vector<AirVal> args_f = args;
            args_t[0] = tex_arg; args_t[0].ptr = *tex_arg.ptr.sel_true;
            args_f[0] = tex_arg; args_f[0].ptr = *tex_arg.ptr.sel_false;
            ++dynamic_cf_depth_;
            nir_if *nif = nir_push_if(&b_, tex_arg.ptr.sel_cond);
            AirVal tmp_t;
            const bool ok_t = lower_intrinsic_call(name, inst, args_t, tmp_t);
            nir_push_else(&b_, nif);
            AirVal tmp_f;
            const bool ok_f = ok_t && lower_intrinsic_call(name, inst, args_f, tmp_f);
            nir_pop_if(&b_, nif);
            --dynamic_cf_depth_;
            return ok_t && ok_f;
        }
        if (tex_arg.ptr.kind == PtrKind::Texture && tex_arg.ptr.null_tex_cond) {
            nir_def *ncond = tex_arg.ptr.null_tex_cond;
            bool bv = false;
            if (eval_const_bool(ncond, bv)) {
                if (bv) return true;
                std::vector<AirVal> next_args = args;
                next_args[0] = tex_arg;
                next_args[0].ptr.null_tex_cond = nullptr;
                next_args[0].ptr.is_null_tex = false;
                return lower_intrinsic_call(name, inst, next_args, out);
            }
            std::vector<AirVal> next_args = args;
            next_args[0] = tex_arg;
            next_args[0].ptr.null_tex_cond = nullptr;
            next_args[0].ptr.is_null_tex = false;
            ++dynamic_cf_depth_;
            nir_if *nif = nir_push_if(&b_, nir_inot(&b_, ncond));
            AirVal tmp;
            const bool ok = lower_intrinsic_call(name, inst, next_args, tmp);
            nir_pop_if(&b_, nif);
            --dynamic_cf_depth_;
            return ok;
        }
        if (tex_arg.ptr.kind != PtrKind::Texture && tex_arg.ptr.kind != PtrKind::GlobalAddr) {
            return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC,
                        "intrinsic: " + name + " arg 0 is not a texture (" +
                            std::string(ptr_kind_name(tex_arg.ptr.kind)) + ")");
        }
        const PointerRef &tex_ptr = tex_arg.ptr;
        if (!args[1].is_ptr || args[1].ptr.kind != PtrKind::ThreadgroupBuffer) {
            return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC, "intrinsic: " + name + " slice argument is not an imageblock pointer");
        }
        if (!args[2].ssa || !args[3].ssa || !args[4].ssa || !args[5].ssa) {
            return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC, "intrinsic: " + name + " missing region/origin operands");
        }

        // Parse element type suffix after last '.' (e.g. v4f32, v4f16, v2f16, f32, f16, v4i32, v4i16, v4i8, i32, i16, i8)
        uint32_t elem_comps = 4u;
        uint32_t elem_bits  = 32u;
        bool elem_is_float  = true;
        bool elem_is_signed = contains(name, ".s.");
        const size_t last_dot = name.rfind('.');
        if (last_dot != std::string::npos && last_dot + 1u < name.size()) {
            std::string suf = name.substr(last_dot + 1u);
            size_t p = 0u;
            if (suf.size() >= 2u && suf[0] == 'v' && suf[1] >= '1' && suf[1] <= '4') {
                elem_comps = static_cast<uint32_t>(suf[1] - '0');
                p = 2u;
            } else {
                elem_comps = 1u;
            }
            if (p < suf.size() && (suf[p] == 'f' || suf[p] == 'i')) {
                elem_is_float = (suf[p] == 'f');
                const int bw = std::atoi(suf.c_str() + p + 1u);
                if (bw == 8 || bw == 16 || bw == 32) {
                    elem_bits = static_cast<uint32_t>(bw);
                } else {
                    return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC,
                                "intrinsic: " + name + " unrecognized slice element " + suf);
                }
            } else {
                return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC,
                            "intrinsic: " + name + " unrecognized slice element " + suf);
            }
        }

        nir_def *ib_base = load_imgblk_param_u32(384u, (b_.shader->info.shared_size + 15u) & ~15u);
        nir_def *ib_w    = load_imgblk_param_u32(388u, meta_.local_size[0] ? meta_.local_size[0] : 16u);
        nir_def *ib_h    = load_imgblk_param_u32(392u, meta_.local_size[1] ? meta_.local_size[1] : 16u);

        // Slice pointer encodes the field offset inside each pixel struct:
        // field_off = (slice_byte_off - ib_base) % imgblk_data_size_
        nir_def *slice_off = args[1].ptr.byte_offset ? args[1].ptr.byte_offset : nir_imm_int(&b_, 0);
        if (args[1].ptr.shared_base != 0u) {
            slice_off = nir_iadd_imm(&b_, slice_off, static_cast<int>(args[1].ptr.shared_base));
        }
        nir_def *rel_off = nir_isub(&b_, slice_off, ib_base);
        nir_def *field_off = nir_umod(&b_, rel_off, nir_imm_int(&b_, static_cast<int>(imgblk_data_size_)));

        nir_def *has_sub = (args[2].ssa->bit_size == 1u)
            ? args[2].ssa
            : nir_ine_imm(&b_, args[2].ssa, 0);
        nir_def *src_orig_in = as_u32(resize_vec(args[3].ssa, 2));
        nir_def *src_size_in = as_u32(resize_vec(args[4].ssa, 2));
        nir_def *dst_orig    = as_u32(resize_vec(args[5].ssa, 2));
        nir_def *arr_slice   = (is_array && args[6].ssa) ? as_u32(args[6].ssa) : nir_imm_int(&b_, 0);
        const size_t lod_idx = is_array ? 7u : 6u;
        nir_def *lod = (lod_idx < args.size() && args[lod_idx].ssa) ? as_u32(args[lod_idx].ssa) : nir_imm_int(&b_, 0);
        if (lod->num_components != 1u) lod = nir_channel(&b_, lod, 0);
        if (arr_slice->num_components != 1u) arr_slice = nir_channel(&b_, arr_slice, 0);

        nir_def *eff_src_x = nir_bcsel(&b_, has_sub, nir_channel(&b_, src_orig_in, 0), nir_imm_int(&b_, 0));
        nir_def *eff_src_y = nir_bcsel(&b_, has_sub, nir_channel(&b_, src_orig_in, 1), nir_imm_int(&b_, 0));
        nir_def *eff_w     = nir_bcsel(&b_, has_sub, nir_channel(&b_, src_size_in, 0), ib_w);
        nir_def *eff_h     = nir_bcsel(&b_, has_sub, nir_channel(&b_, src_size_in, 1), ib_h);
        nir_def *dst_ox    = nir_channel(&b_, dst_orig, 0);
        nir_def *dst_oy    = nir_channel(&b_, dst_orig, 1);

        nir_def *lid = nir_load_local_invocation_id(&b_);
        nir_def *wgs = nir_load_workgroup_size(&b_);
        nir_def *lid_x = nir_channel(&b_, lid, 0);
        nir_def *lid_y = nir_channel(&b_, lid, 1);
        nir_def *wgs_x = nir_umax(&b_, nir_channel(&b_, wgs, 0), nir_imm_int(&b_, 1));
        nir_def *wgs_y = nir_umax(&b_, nir_channel(&b_, wgs, 1), nir_imm_int(&b_, 1));

        nir_variable *y_var = nir_local_variable_create(b_.impl, glsl_uint_type(), "ib_y");
        nir_variable *x_var = nir_local_variable_create(b_.impl, glsl_uint_type(), "ib_x");
        nir_store_var(&b_, y_var, lid_y, 1);

        nir_loop *loop_y = nir_push_loop(&b_);
        nir_def *cur_y = nir_load_var(&b_, y_var);
        nir_if *brk_y = nir_push_if(&b_, nir_uge(&b_, cur_y, eff_h));
        nir_jump(&b_, nir_jump_break);
        nir_pop_if(&b_, brk_y);

        nir_def *sy = nir_iadd(&b_, eff_src_y, cur_y);
        nir_if *in_y = nir_push_if(&b_, nir_ult(&b_, sy, ib_h));
        nir_store_var(&b_, x_var, lid_x, 1);

        nir_loop *loop_x = nir_push_loop(&b_);
        nir_def *cur_x = nir_load_var(&b_, x_var);
        nir_if *brk_x = nir_push_if(&b_, nir_uge(&b_, cur_x, eff_w));
        nir_jump(&b_, nir_jump_break);
        nir_pop_if(&b_, brk_x);

        nir_def *sx = nir_iadd(&b_, eff_src_x, cur_x);
        nir_if *in_x = nir_push_if(&b_, nir_ult(&b_, sx, ib_w));

        nir_def *pix_idx  = nir_iadd(&b_, nir_imul(&b_, sy, ib_w), sx);
        nir_def *sh_addr  = nir_iadd(&b_, nir_iadd(&b_, ib_base,
                                                   nir_imul_imm(&b_, pix_idx, static_cast<int>(imgblk_data_size_))),
                                     field_off);
        struct _nir_load_shared_indices lidx{};
        lidx.base = 0;
        lidx.align_mul = std::max<uint32_t>(1u, elem_bits / 8u);
        lidx.align_offset = 0;
        nir_def *val = _nir_build_load_shared(&b_, elem_comps, elem_bits, sh_addr, lidx);

        // Convert loaded slice element to image_store compatible vector (4 components, 16/32-bit)
        nir_alu_type store_type = nir_type_float32;
        if (elem_is_float) {
            if (elem_bits == 16u && !opts_.allow_fp16) {
                val = nir_f2f32(&b_, val);
                store_type = nir_type_float32;
            } else {
                store_type = static_cast<nir_alu_type>(nir_type_float | val->bit_size);
            }
        } else {
            if (val->bit_size < 32u) {
                val = elem_is_signed ? nir_i2i32(&b_, val) : nir_u2u32(&b_, val);
            }
            store_type = elem_is_signed ? nir_type_int32 : nir_type_uint32;
        }
        if (val->num_components < 4u) {
            nir_def *lanes[4];
            nir_def *zero_c = elem_is_float
                ? ((val->bit_size == 16u) ? nir_imm_float16(&b_, 0.0f) : nir_imm_float(&b_, 0.0f))
                : nir_imm_intN_t(&b_, 0, val->bit_size);
            nir_def *one_c = elem_is_float
                ? ((val->bit_size == 16u) ? nir_imm_float16(&b_, 1.0f) : nir_imm_float(&b_, 1.0f))
                : nir_imm_intN_t(&b_, 1, val->bit_size);
            for (uint32_t ci = 0u; ci < 4u; ++ci) {
                lanes[ci] = (ci < val->num_components) ? nir_channel(&b_, val, ci)
                                                       : ((ci == 3u) ? one_c : zero_c);
            }
            val = nir_vec(&b_, lanes, 4);
        }

        nir_def *dcoord_lanes[4] = {
            nir_iadd(&b_, dst_ox, cur_x),
            nir_iadd(&b_, dst_oy, cur_y),
            arr_slice,
            nir_imm_int(&b_, 0),
        };
        nir_def *dcoord = nir_vec(&b_, dcoord_lanes, 4);
        if (opts_.bindless) {
            bool redirected_mip = false;
            nir_def *h = make_tex_mip_write_bindless_handle(tex_ptr, lod, redirected_mip);
            if (!h) return false;
            struct _nir_bindless_image_store_indices sidx{};
            sidx.image_dim = GLSL_SAMPLER_DIM_2D;
            sidx.image_array = is_array;
            sidx.format = PIPE_FORMAT_NONE;
            sidx.src_type = store_type;
            _nir_build_bindless_image_store(&b_, h, dcoord, nir_imm_int(&b_, 0), val,
                                            redirected_mip ? nir_imm_int(&b_, 0) : lod, sidx);
        } else {
            struct _nir_image_store_indices sidx{};
            sidx.image_dim = GLSL_SAMPLER_DIM_2D;
            sidx.image_array = is_array;
            sidx.format = PIPE_FORMAT_NONE;
            sidx.src_type = store_type;
            _nir_build_image_store(&b_, nir_imm_int(&b_, static_cast<int>(tex_ptr.metal_index)),
                                   dcoord, nir_imm_int(&b_, 0), val, lod, sidx);
        }
        nir_pop_if(&b_, in_x);
        nir_store_var(&b_, x_var, nir_iadd(&b_, cur_x, wgs_x), 1);
        nir_pop_loop(&b_, loop_x);

        nir_pop_if(&b_, in_y);
        nir_store_var(&b_, y_var, nir_iadd(&b_, cur_y, wgs_y), 1);
        nir_pop_loop(&b_, loop_y);

        meta_.has_imageblock_write = true;
        return true;
    }

    // Visible function table lookup: ptr @air.get_function_pointer_visible_function_table(ptr %vft, i32 %idx)
    if (name == "air.get_function_pointer_visible_function_table") {
        if (args.size() >= 1 && args[0].is_ptr && args[0].ptr.kind == PtrKind::PredicatedOff) {
            out.is_ptr = true;
            out.ptr.kind = PtrKind::PredicatedOff;
            out.ptr.byte_offset = nir_imm_int(&b_, 0);
            return true;
        }
        if (args.size() < 2 || !args[0].is_ptr || args[0].ptr.kind != PtrKind::VisibleFuncTable || !args[1].ssa) {
            return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC, name + " invalid operands");
        }
        nir_def *vidx = as_u32(args[1].ssa);
        out.is_ptr = true;
        out.ptr.kind = PtrKind::VisibleFuncPtr;
        out.ptr.vft_location = args[0].ptr.vft_location;
        out.ptr.vft_index = vidx;
        out.ptr.byte_offset = vidx;
        return true;
    }

    // Null texture helpers: air.get_null_texture_* / air.is_null_texture_*
    if (starts_with(name, "air.get_null_texture_")) {
        out.is_ptr = true;
        out.ptr.kind = PtrKind::Texture;
        out.ptr.is_null_tex = true;
        out.ptr.null_tex_cond = nir_imm_true(&b_);
        out.ptr.byte_offset = nir_imm_int(&b_, 0);
        return true;
    }
    if (starts_with(name, "air.is_null_texture_")) {
        auto eval_tex_is_null = [&](auto &self, const PointerRef &tp) -> nir_def * {
            nir_def *dyn_null_cond = tp.null_tex_cond;
            if (dyn_null_cond) {
                bool const_null = false;
                if (eval_const_bool(dyn_null_cond, const_null)) {
                    if (const_null) return nir_imm_true(&b_);
                    dyn_null_cond = nullptr;
                }
            }
            nir_def *leaf = nullptr;
            if (tp.kind == PtrKind::Selected && tp.sel_cond && tp.sel_true && tp.sel_false) {
                leaf = nir_bcsel(&b_, tp.sel_cond, self(self, *tp.sel_true), self(self, *tp.sel_false));
            } else if (tp.is_null_tex || tp.kind == PtrKind::Invalid || tp.kind == PtrKind::PredicatedOff) {
                return nir_imm_true(&b_);
            } else {
                // Runtime texture leaf: query LOD 0 width == 0 via nir_txs (pairs with
                // NUM_ELEMENTS=0 null descriptor in descriptors_a830.cpp).
                uint32_t eff_tex_dim = tp.tex_dim;
                bool is_array = tp.tex_array;
                if (tp.kind == PtrKind::GlobalAddr) {
                    parse_tex_dim_from_intrinsic(name, eff_tex_dim, is_array);
                }
                uint32_t res_comps = 0u;
                nir_def *qdef = emit_tex_query(tp, eff_tex_dim, is_array, nir_texop_txs,
                                               nir_imm_int(&b_, 0), res_comps);
                nir_def *w = (res_comps > 1u) ? nir_channel(&b_, qdef, 0) : qdef;
                leaf = nir_ieq_imm(&b_, w, 0);
            }
            return dyn_null_cond ? nir_ior(&b_, dyn_null_cond, leaf) : leaf;
        };
        if (!args.empty() && args[0].is_ptr) {
            out.ssa = eval_tex_is_null(eval_tex_is_null, args[0].ptr);
        } else {
            out.ssa = nir_imm_true(&b_);
        }
        return true;
    }

    // Render-target raster sample count query (MSL get_num_samples() -> air.get_num_samples{.i32,.i16})
    if (name == "air.get_num_samples.i32" || name == "air.get_num_samples.i16" ||
        name == "air.get_num_samples") {
        const uint32_t raw_ns = opts_.single_sample
            ? 1u
            : ((opts_.raster_sample_count > 1u)
                   ? opts_.raster_sample_count
                   : ((entry_.stage == AirStage::Fragment && opts_.local_size_override[0] > 1u)
                          ? opts_.local_size_override[0]
                          : 1u));
        const uint32_t ns = (raw_ns == 2u || raw_ns == 4u) ? raw_ns : 1u;
        out.ssa = (name == "air.get_num_samples.i16")
            ? nir_imm_intN_t(&b_, ns, 16)
            : nir_imm_int(&b_, static_cast<int>(ns));
        return true;
    }

    // Texture, depth-texture & image operations
    if (starts_with(name, "air.fence_texture_")) {
        struct _nir_barrier_indices idx{};
        idx.execution_scope = SCOPE_NONE;
        idx.memory_scope = SCOPE_DEVICE;
        idx.memory_semantics = static_cast<nir_memory_semantics>(NIR_MEMORY_ACQ_REL);
        idx.memory_modes = static_cast<nir_variable_mode>(nir_var_image | nir_var_mem_ssbo);
        _nir_build_barrier(&b_, idx);
        return true;
    }
    if (starts_with(name, "air.sample_texture_") || starts_with(name, "air.sample_depth_") ||
        starts_with(name, "air.sample_compare_") ||
        starts_with(name, "air.read_texture_") || starts_with(name, "air.read_depth_") ||
        starts_with(name, "air.write_texture_") ||
        starts_with(name, "air.atomic_fetch_") ||
        starts_with(name, "air.atomic_exchange_explicit_texture_") ||
        starts_with(name, "air.atomic_compare_exchange_weak_explicit_texture_") ||
        starts_with(name, "air.gather_") ||
        starts_with(name, "air.get_width_texture_") || starts_with(name, "air.get_width_depth_") ||
        starts_with(name, "air.get_height_texture_") || starts_with(name, "air.get_height_depth_") ||
        starts_with(name, "air.get_depth_texture_") ||
        starts_with(name, "air.get_array_size_texture_") || starts_with(name, "air.get_array_size_depth_") ||
        starts_with(name, "air.get_num_mip_levels_texture_") || starts_with(name, "air.get_num_mip_levels_depth_") ||
        starts_with(name, "air.get_num_samples_texture_") || starts_with(name, "air.get_num_samples_depth_")) {
        return lower_texture_call(name, inst, args, out);
    }

    // Conversions
    if (starts_with(name, "air.convert.") && !args.empty() && args[0].ssa) {
        nir_def *r = lower_air_convert(name, args[0].ssa);
        if (!r) return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC, "unsupported air.convert variant: " + name);
        out.ssa = r;
        return true;
    }

    // Pack / Unpack helpers (both air.unpack.unorm4x8.* and air.unpack.unorm.4x8.* spellings)
    if ((starts_with(name, "air.unpack.unorm.rgb10a2.") || starts_with(name, "air.unpack.unorm10a2.")) &&
        !args.empty() && args[0].ssa) {
        nir_def *u = as_u32(args[0].ssa);
        const uint32_t bs = (contains(name, "f16") && opts_.allow_fp16) ? 16u : 32u;
        nir_def *c0 = nir_fmul_imm(&b_, nir_u2f32(&b_, nir_iand_imm(&b_, u, 0x3FF)), 1.0 / 1023.0);
        nir_def *c1 = nir_fmul_imm(&b_, nir_u2f32(&b_, nir_iand_imm(&b_, nir_ushr_imm(&b_, u, 10), 0x3FF)), 1.0 / 1023.0);
        nir_def *c2 = nir_fmul_imm(&b_, nir_u2f32(&b_, nir_iand_imm(&b_, nir_ushr_imm(&b_, u, 20), 0x3FF)), 1.0 / 1023.0);
        nir_def *c3 = nir_fmul_imm(&b_, nir_u2f32(&b_, nir_ushr_imm(&b_, u, 30)), 1.0 / 3.0);
        nir_def *v = nir_vec4(&b_, c0, c1, c2, c3);
        out.ssa = (bs == 16) ? nir_f2f16(&b_, v) : v;
        return true;
    }
    if ((starts_with(name, "air.pack.unorm.rgb10a2.") || starts_with(name, "air.pack.unorm10a2.")) &&
        !args.empty() && args[0].ssa) {
        nir_def *v = args[0].ssa;
        if (v->bit_size == 16) v = nir_f2f32(&b_, v);
        nir_def *r = nir_f2u32(&b_, nir_fround_even(&b_, nir_fmul_imm(&b_, nir_fsat(&b_, nir_channel(&b_, v, 0)), 1023.0)));
        nir_def *g = nir_f2u32(&b_, nir_fround_even(&b_, nir_fmul_imm(&b_, nir_fsat(&b_, nir_channel(&b_, v, 1)), 1023.0)));
        nir_def *bl = nir_f2u32(&b_, nir_fround_even(&b_, nir_fmul_imm(&b_, nir_fsat(&b_, nir_channel(&b_, v, 2)), 1023.0)));
        nir_def *a = nir_f2u32(&b_, nir_fround_even(&b_, nir_fmul_imm(&b_, nir_fsat(&b_, nir_channel(&b_, v, 3)), 3.0)));
        out.ssa = nir_ior(&b_, nir_ior(&b_, r, nir_ishl_imm(&b_, g, 10)),
                          nir_ior(&b_, nir_ishl_imm(&b_, bl, 20), nir_ishl_imm(&b_, a, 30)));
        return true;
    }
    if ((starts_with(name, "air.unpack.unorm.4x8.") || starts_with(name, "air.unpack.unorm4x8.")) &&
        !args.empty() && args[0].ssa) {
        nir_def *v = nir_unpack_unorm_4x8(&b_, as_u32(args[0].ssa));
        out.ssa = (contains(name, "f16") && opts_.allow_fp16) ? nir_f2f16(&b_, v) : v;
        return true;
    }
    if ((starts_with(name, "air.pack.unorm.4x8.") || starts_with(name, "air.pack.unorm4x8.")) &&
        !args.empty() && args[0].ssa) {
        nir_def *v = args[0].ssa;
        if (v->bit_size == 16) v = nir_f2f32(&b_, v);
        out.ssa = nir_pack_unorm_4x8(&b_, v);
        return true;
    }
    if ((starts_with(name, "air.unpack.snorm.4x8.") || starts_with(name, "air.unpack.snorm4x8.")) &&
        !args.empty() && args[0].ssa) {
        nir_def *v = nir_unpack_snorm_4x8(&b_, as_u32(args[0].ssa));
        out.ssa = (contains(name, "f16") && opts_.allow_fp16) ? nir_f2f16(&b_, v) : v;
        return true;
    }
    if ((starts_with(name, "air.pack.snorm.4x8.") || starts_with(name, "air.pack.snorm4x8.")) &&
        !args.empty() && args[0].ssa) {
        nir_def *v = args[0].ssa;
        if (v->bit_size == 16) v = nir_f2f32(&b_, v);
        out.ssa = nir_pack_snorm_4x8(&b_, v);
        return true;
    }
    if ((starts_with(name, "air.unpack.unorm.2x16.") || starts_with(name, "air.unpack.unorm2x16.")) &&
        !args.empty() && args[0].ssa) {
        nir_def *v = nir_unpack_unorm_2x16(&b_, as_u32(args[0].ssa));
        out.ssa = (contains(name, "f16") && opts_.allow_fp16) ? nir_f2f16(&b_, v) : v;
        return true;
    }
    if ((starts_with(name, "air.pack.unorm.2x16.") || starts_with(name, "air.pack.unorm2x16.")) &&
        !args.empty() && args[0].ssa) {
        nir_def *v = args[0].ssa;
        if (v->bit_size == 16) v = nir_f2f32(&b_, v);
        out.ssa = nir_pack_unorm_2x16(&b_, v);
        return true;
    }
    if ((starts_with(name, "air.unpack.snorm.2x16.") || starts_with(name, "air.unpack.snorm2x16.")) &&
        !args.empty() && args[0].ssa) {
        nir_def *v = nir_unpack_snorm_2x16(&b_, as_u32(args[0].ssa));
        out.ssa = (contains(name, "f16") && opts_.allow_fp16) ? nir_f2f16(&b_, v) : v;
        return true;
    }
    if ((starts_with(name, "air.pack.snorm.2x16.") || starts_with(name, "air.pack.snorm2x16.")) &&
        !args.empty() && args[0].ssa) {
        nir_def *v = args[0].ssa;
        if (v->bit_size == 16) v = nir_f2f32(&b_, v);
        out.ssa = nir_pack_snorm_2x16(&b_, v);
        return true;
    }
    if ((starts_with(name, "air.pack.unorm.rgb565.") || starts_with(name, "air.pack.unorm565.")) &&
        !args.empty() && args[0].ssa) {
        nir_def *v = args[0].ssa;
        if (v->bit_size == 16) v = nir_f2f32(&b_, v);
        nir_def *r = nir_f2u32(&b_, nir_fround_even(&b_, nir_fmul_imm(&b_, nir_fsat(&b_, nir_channel(&b_, v, 0)), 31.0)));
        nir_def *g = nir_f2u32(&b_, nir_fround_even(&b_, nir_fmul_imm(&b_, nir_fsat(&b_, nir_channel(&b_, v, 1)), 63.0)));
        nir_def *bl = nir_f2u32(&b_, nir_fround_even(&b_, nir_fmul_imm(&b_, nir_fsat(&b_, nir_channel(&b_, v, 2)), 31.0)));
        nir_def *packed = nir_ior(&b_, r, nir_ior(&b_, nir_ishl_imm(&b_, g, 5), nir_ishl_imm(&b_, bl, 11)));
        uint32_t dnc = 1, dbs = 16; bool dfp = false;
        get_vec_info(inst.type_id, dnc, dbs, dfp);
        out.ssa = (dbs == 16) ? nir_u2u16(&b_, packed) : packed;
        return true;
    }
    if ((starts_with(name, "air.unpack.unorm.rgb565.") || starts_with(name, "air.unpack.unorm565.")) &&
        !args.empty() && args[0].ssa) {
        nir_def *u = as_u32(args[0].ssa);
        nir_def *r = nir_fmul_imm(&b_, nir_u2f32(&b_, nir_iand_imm(&b_, u, 0x1F)), 1.0 / 31.0);
        nir_def *g = nir_fmul_imm(&b_, nir_u2f32(&b_, nir_iand_imm(&b_, nir_ushr_imm(&b_, u, 5), 0x3F)), 1.0 / 63.0);
        nir_def *bl = nir_fmul_imm(&b_, nir_u2f32(&b_, nir_iand_imm(&b_, nir_ushr_imm(&b_, u, 11), 0x1F)), 1.0 / 31.0);
        nir_def *v = nir_vec3(&b_, r, g, bl);
        out.ssa = (contains(name, "f16") && opts_.allow_fp16) ? nir_f2f16(&b_, v) : v;
        return true;
    }

    // Memory fence & device-coherent load/store
    if (name == "air.atomic.fence") {
        struct _nir_barrier_indices idx{};
        idx.execution_scope = SCOPE_NONE;
        idx.memory_scope = SCOPE_DEVICE;
        idx.memory_semantics = static_cast<nir_memory_semantics>(NIR_MEMORY_ACQ_REL);
        idx.memory_modes = static_cast<nir_variable_mode>(nir_var_mem_ssbo | nir_var_mem_shared | nir_var_image);
        _nir_build_barrier(&b_, idx);
        return true;
    }
    if (starts_with(name, "air.store.device_coherent.") && args.size() >= 2) {
        if (args[0].is_ptr) return lower_store(args[0].ptr, args[1], 4);
        if (args[1].is_ptr) return lower_store(args[1].ptr, args[0], 4);
        return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC, name + " missing pointer");
    }
    if (starts_with(name, "air.load.device_coherent.") && !args.empty() && args[0].is_ptr) {
        return lower_load(args[0].ptr, inst.type_id, 4, out);
    }
    if ((starts_with(name, "llvm.fshl.") || starts_with(name, "llvm.fshr.")) &&
        args.size() >= 3 && args[0].ssa && args[1].ssa && args[2].ssa) {
        const bool is_left = starts_with(name, "llvm.fshl.");
        nir_def *a = args[0].ssa;
        nir_def *bv = args[1].ssa;
        const uint32_t w = a->bit_size;
        nir_def *s = nir_iand_imm(&b_, args[2].ssa, static_cast<int64_t>(w - 1u));
        nir_def *inv_s = nir_isub(&b_, nir_imm_intN_t(&b_, w, s->bit_size), s);
        nir_def *s32 = as_u32(s);
        nir_def *inv32 = as_u32(inv_s);
        nir_def *shifted = is_left
                               ? nir_ior(&b_, nir_ishl(&b_, a, s32), nir_ushr(&b_, bv, inv32))
                               : nir_ior(&b_, nir_ishl(&b_, a, inv32), nir_ushr(&b_, bv, s32));
        out.ssa = nir_bcsel(&b_, nir_ieq_imm(&b_, s, 0), is_left ? a : bv, shifted);
        return true;
    }

    // Atomics: air.atomic.global.<op>.* / air.atomic.local.<op>.*
    if (starts_with(name, "air.atomic.global.") || starts_with(name, "air.atomic.local.")) {
        const bool is_local = starts_with(name, "air.atomic.local.");
        if (args.empty() || !args[0].is_ptr) {
            return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC, name + " missing pointer");
        }
        const PointerRef &ptr = args[0].ptr;
        if (contains(name, ".load.")) {
            return lower_load(ptr, inst.type_id, 4, out);
        }
        if (contains(name, ".store.") && args.size() >= 2) {
            return lower_store(ptr, args[1], 4);
        }
        if (contains(name, ".cmpxchg.") && args.size() >= 3 && args[2].ssa) {
            if (args[1].ssa) {
                nir_def *old = nullptr;
                if (!lower_atomic_cmpxchg(ptr, args[1].ssa, args[2].ssa, is_local, old)) return false;
                out.ssa = old;
                return true;
            }
            if (args[1].is_ptr) {
                // Apple AIR atomic_compare_exchange_weak_explicit:
                //   iN @air.atomic.{global,local}.cmpxchg.weak.iN(
                //       ptr atomic_obj, ptr expected_ptr, iN desired, ...)
                // Loads *expected_ptr, runs atomic cmpxchg(obj, expected, desired) -> old,
                // writes old back to *expected_ptr (no-op on success since old == expected;
                // updates *expected_ptr on failure), and returns old (or i1 ok if i1).
                const uint32_t val_tid = args[2].type_id;
                const uint32_t align = (args[2].ssa->bit_size == 64u) ? 8u : 4u;
                AirVal exp_val;
                if (!lower_load(args[1].ptr, val_tid, align, exp_val) || !exp_val.ssa) {
                    return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC,
                                name + " failed to load expected pointer");
                }
                nir_def *old = nullptr;
                if (!lower_atomic_cmpxchg(ptr, exp_val.ssa, args[2].ssa, is_local, old)) return false;
                AirVal old_val;
                old_val.type_id = val_tid;
                old_val.ssa = old;
                if (!lower_store(args[1].ptr, old_val, align)) return false;
                const bool ret_i1 = (inst.type_id < cur_mod_->types.size() &&
                                     cur_mod_->types[inst.type_id].kind == TypeKind::Integer &&
                                     cur_mod_->types[inst.type_id].bit_width == 1u);
                out.ssa = ret_i1 ? nir_ieq(&b_, old, exp_val.ssa) : old;
                return true;
            }
        }
        if (args.size() >= 2 && args[1].ssa) {
            const bool is_fp = contains(name, ".f32") || contains(name, ".f16");
            const bool is_s = contains(name, ".s.");
            nir_def *val = args[1].ssa;
            std::string op_str;
            if (contains(name, ".add.")) op_str = "add";
            else if (contains(name, ".sub.")) { op_str = "add"; val = is_fp ? nir_fneg(&b_, val) : nir_ineg(&b_, val); }
            else if (contains(name, ".xchg.") || contains(name, ".exchange.")) op_str = "xchg";
            else if (contains(name, ".and.")) op_str = "and";
            else if (contains(name, ".or."))  op_str = "or";
            else if (contains(name, ".xor.")) op_str = "xor";
            else if (contains(name, ".min.")) op_str = "min";
            else if (contains(name, ".max.")) op_str = "max";
            else return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC, "unsupported atomic intrinsic: " + name);
            const nir_atomic_op aop = map_atomic_op(op_str, is_s, is_fp);
            nir_def *old = nullptr;
            if (!lower_atomic_rmw(ptr, aop, val, is_local, old)) return false;
            out.ssa = old;
            return true;
        }
    }

    // Normalize air.fast_<op> -> air.<op> for math intrinsics
    std::string op = name;
    if (starts_with(op, "air.fast_")) {
        op = "air." + op.substr(9);
    }

    // Math & ALU intrinsics (preserves native FP16 bit_size=16 directly!)
    auto a0 = [&]() -> nir_def * { return (!args.empty() && args[0].ssa) ? args[0].ssa : nullptr; };
    auto a1 = [&]() -> nir_def * { return (args.size() >= 2 && args[1].ssa) ? args[1].ssa : nullptr; };
    auto a2 = [&]() -> nir_def * { return (args.size() >= 3 && args[2].ssa) ? args[2].ssa : nullptr; };

    if ((starts_with(name, "air.fast_fma.") || starts_with(name, "llvm.fmuladd.") ||
         starts_with(name, "air.mad.") || starts_with(name, "air.fast_mad.")) && a0() && a1() && a2()) {
        // Fast/contractable MAD -> native A740 hardware mad.f16 / mad.f32!
        out.ssa = nir_fmad(&b_, a0(), a1(), a2());
        return true;
    }
    if ((starts_with(name, "air.fma.") || starts_with(name, "llvm.fma.")) && a0() && a1() && a2()) {
        // Match Mesa SPIR-V GLSLstd450Fma (vtn_glsl450.c:172): emit nir_ffma_weak so backends with
        // hardware ffma emit fused FMA, while Adreno 740 (has_fmad, !has_ffma) lowers cleanly to
        // hardware mad.f16 / mad.f32 without hitting unsupported nir_op_ffma!
        out.ssa = nir_ffma_weak(&b_, a0(), a1(), a2());
        return true;
    }
    if (starts_with(op, "air.saturate.") && a0()) {
        out.ssa = nir_fsat(&b_, a0());
        return true;
    }
    if ((starts_with(op, "air.fabs.") || starts_with(op, "llvm.fabs.")) && a0()) {
        out.ssa = nir_fabs(&b_, a0());
        return true;
    }
    if ((starts_with(op, "air.fmax.") || starts_with(op, "llvm.maxnum.")) && a0() && a1()) {
        out.ssa = nir_fmax(&b_, a0(), a1());
        return true;
    }
    if ((starts_with(op, "air.fmin.") || starts_with(op, "llvm.minnum.")) && a0() && a1()) {
        out.ssa = nir_fmin(&b_, a0(), a1());
        return true;
    }
    if (starts_with(op, "llvm.maximum.") && a0() && a1()) {
        nir_def *x = a0(), *y = a1();
        nir_def *x_nan = nir_fneu(&b_, x, x);
        nir_def *y_nan = nir_fneu(&b_, y, y);
        out.ssa = nir_bcsel(&b_, x_nan, x, nir_bcsel(&b_, y_nan, y, nir_fmax(&b_, x, y)));
        return true;
    }
    if (starts_with(op, "llvm.minimum.") && a0() && a1()) {
        nir_def *x = a0(), *y = a1();
        nir_def *x_nan = nir_fneu(&b_, x, x);
        nir_def *y_nan = nir_fneu(&b_, y, y);
        out.ssa = nir_bcsel(&b_, x_nan, x, nir_bcsel(&b_, y_nan, y, nir_fmin(&b_, x, y)));
        return true;
    }
    if (starts_with(op, "air.fmax3.") && a0() && a1() && a2()) {
        out.ssa = nir_fmax(&b_, nir_fmax(&b_, a0(), a1()), a2());
        return true;
    }
    if (starts_with(op, "air.fmin3.") && a0() && a1() && a2()) {
        out.ssa = nir_fmin(&b_, nir_fmin(&b_, a0(), a1()), a2());
        return true;
    }
    if (starts_with(op, "air.fmedian3.") && a0() && a1() && a2()) {
        nir_def *a = a0(), *b = a1(), *c = a2();
        out.ssa = nir_fmax(&b_, nir_fmin(&b_, a, b), nir_fmin(&b_, nir_fmax(&b_, a, b), c));
        return true;
    }
    if (starts_with(op, "air.min3.") && a0() && a1() && a2()) {
        if (contains(op, ".s.")) {
            out.ssa = nir_imin(&b_, nir_imin(&b_, a0(), a1()), a2());
            return true;
        }
        if (contains(op, ".u.")) {
            out.ssa = nir_umin(&b_, nir_umin(&b_, a0(), a1()), a2());
            return true;
        }
    }
    if (starts_with(op, "air.max3.") && a0() && a1() && a2()) {
        if (contains(op, ".s.")) {
            out.ssa = nir_imax(&b_, nir_imax(&b_, a0(), a1()), a2());
            return true;
        }
        if (contains(op, ".u.")) {
            out.ssa = nir_umax(&b_, nir_umax(&b_, a0(), a1()), a2());
            return true;
        }
    }
    if (starts_with(op, "air.median3.") && a0() && a1() && a2()) {
        nir_def *a = a0(), *b = a1(), *c = a2();
        if (contains(op, ".s.")) {
            out.ssa = nir_imax(&b_, nir_imin(&b_, a, b), nir_imin(&b_, nir_imax(&b_, a, b), c));
            return true;
        }
        if (contains(op, ".u.")) {
            out.ssa = nir_umax(&b_, nir_umin(&b_, a, b), nir_umin(&b_, nir_umax(&b_, a, b), c));
            return true;
        }
    }
    if (starts_with(op, "air.clamp.") && a0() && a1() && a2()) {
        if (contains(op, ".s.")) out.ssa = nir_imin(&b_, nir_imax(&b_, a0(), a1()), a2());
        else if (contains(op, ".u.")) out.ssa = nir_umin(&b_, nir_umax(&b_, a0(), a1()), a2());
        else out.ssa = nir_fclamp(&b_, a0(), a1(), a2());
        return true;
    }
    if (starts_with(op, "air.mix.") && a0() && a1() && a2()) {
        out.ssa = nir_flrp(&b_, a0(), a1(), a2());
        return true;
    }
    if (starts_with(op, "air.dot.") && a0() && a1()) {
        out.ssa = nir_fdot(&b_, a0(), a1());
        return true;
    }
    if (starts_with(op, "air.cross.") && a0() && a1()) {
        nir_def *x = a0(), *y = a1();
        nir_def *c0 = nir_fsub(&b_, nir_fmul(&b_, nir_channel(&b_, x, 1), nir_channel(&b_, y, 2)),
                                    nir_fmul(&b_, nir_channel(&b_, x, 2), nir_channel(&b_, y, 1)));
        nir_def *c1 = nir_fsub(&b_, nir_fmul(&b_, nir_channel(&b_, x, 2), nir_channel(&b_, y, 0)),
                                    nir_fmul(&b_, nir_channel(&b_, x, 0), nir_channel(&b_, y, 2)));
        nir_def *c2 = nir_fsub(&b_, nir_fmul(&b_, nir_channel(&b_, x, 0), nir_channel(&b_, y, 1)),
                                    nir_fmul(&b_, nir_channel(&b_, x, 1), nir_channel(&b_, y, 0)));
        out.ssa = nir_vec3(&b_, c0, c1, c2);
        return true;
    }
    if (starts_with(op, "air.length.") && a0()) {
        out.ssa = (a0()->num_components == 1) ? nir_fabs(&b_, a0()) : nir_fsqrt(&b_, nir_fdot(&b_, a0(), a0()));
        return true;
    }
    if (starts_with(op, "air.distance.") && a0() && a1()) {
        nir_def *d = nir_fsub(&b_, a0(), a1());
        out.ssa = (d->num_components == 1) ? nir_fabs(&b_, d) : nir_fsqrt(&b_, nir_fdot(&b_, d, d));
        return true;
    }
    if (starts_with(op, "air.normalize.") && a0()) {
        nir_def *inv_len = nir_frsq(&b_, nir_fdot(&b_, a0(), a0()));
        out.ssa = nir_fmul(&b_, a0(), inv_len);
        return true;
    }
    if (starts_with(op, "air.sign.") && a0()) {
        out.ssa = nir_fsign(&b_, a0());
        return true;
    }
    if ((starts_with(op, "air.sqrt.") || starts_with(op, "llvm.sqrt.")) && a0()) {
        out.ssa = nir_fsqrt(&b_, a0());
        return true;
    }
    if (starts_with(op, "air.rsqrt.") && a0()) {
        out.ssa = nir_frsq(&b_, a0());
        return true;
    }
    if (starts_with(op, "air.rcp.") && a0()) {
        out.ssa = nir_frcp(&b_, a0());
        return true;
    }
    if ((starts_with(op, "air.floor.") || starts_with(op, "llvm.floor.")) && a0()) {
        out.ssa = nir_ffloor(&b_, a0());
        return true;
    }
    if ((starts_with(op, "air.ceil.") || starts_with(op, "llvm.ceil.")) && a0()) {
        out.ssa = nir_fceil(&b_, a0());
        return true;
    }
    if ((starts_with(op, "air.trunc.") || starts_with(op, "llvm.trunc.")) && a0()) {
        out.ssa = nir_ftrunc(&b_, a0());
        return true;
    }
    if ((starts_with(op, "air.rint.") || starts_with(op, "air.round.") ||
         starts_with(op, "llvm.rint.") || starts_with(op, "llvm.roundeven.")) && a0()) {
        out.ssa = nir_fround_even(&b_, a0());
        return true;
    }
    if (starts_with(op, "air.fract.") && a0()) {
        out.ssa = nir_ffract(&b_, a0());
        return true;
    }
    if ((starts_with(op, "air.sin.") || starts_with(op, "llvm.sin.")) && a0()) {
        out.ssa = nir_fsin(&b_, a0());
        return true;
    }
    if ((starts_with(op, "air.cos.") || starts_with(op, "llvm.cos.")) && a0()) {
        out.ssa = nir_fcos(&b_, a0());
        return true;
    }
    if (starts_with(op, "air.tan.") && a0()) {
        out.ssa = nir_fdiv(&b_, nir_fsin(&b_, a0()), nir_fcos(&b_, a0()));
        return true;
    }
    // Helper for pi-scaled trigonometry: reduce x mod 2 into [-1, 1] in FP32 so half inputs
    // never lose precision or overflow when multiplying by pi.
    auto scaled_pi_rad32 = [&](nir_def *x) -> nir_def * {
        nir_def *x32 = (x->bit_size == 16) ? nir_f2f32(&b_, x) : x;
        nir_def *x_red = nir_fsub(&b_, x32,
                                  nir_fmul_imm(&b_, nir_fround_even(&b_, nir_fmul_imm(&b_, x32, 0.5)), 2.0));
        return nir_fmul_imm(&b_, x_red, 3.14159265358979323846);
    };
    if (starts_with(op, "air.sinpi.") && a0()) {
        nir_def *x = a0();
        nir_def *s32 = nir_fsin(&b_, scaled_pi_rad32(x));
        out.ssa = (x->bit_size == 16) ? nir_f2f16(&b_, s32) : s32;
        return true;
    }
    if (starts_with(op, "air.cospi.") && a0()) {
        nir_def *x = a0();
        nir_def *c32 = nir_fcos(&b_, scaled_pi_rad32(x));
        out.ssa = (x->bit_size == 16) ? nir_f2f16(&b_, c32) : c32;
        return true;
    }
    if (starts_with(op, "air.tanpi.") && a0()) {
        nir_def *x = a0();
        nir_def *rad = scaled_pi_rad32(x);
        nir_def *t32 = nir_fdiv(&b_, nir_fsin(&b_, rad), nir_fcos(&b_, rad));
        out.ssa = (x->bit_size == 16) ? nir_f2f16(&b_, t32) : t32;
        return true;
    }
    if ((starts_with(op, "air.sincos.") || starts_with(op, "air.sincospi.")) && a0()) {
        nir_def *x = a0();
        const bool is_pi = starts_with(op, "air.sincospi.");
        nir_def *sv = nullptr;
        nir_def *cv = nullptr;
        if (is_pi) {
            nir_def *rad = scaled_pi_rad32(x);
            nir_def *s32 = nir_fsin(&b_, rad);
            nir_def *c32 = nir_fcos(&b_, rad);
            sv = (x->bit_size == 16) ? nir_f2f16(&b_, s32) : s32;
            cv = (x->bit_size == 16) ? nir_f2f16(&b_, c32) : c32;
        } else {
            sv = nir_fsin(&b_, x);
            cv = nir_fcos(&b_, x);
        }
        if (args.size() >= 2 && args[1].is_ptr) {
            AirVal cos_val;
            cos_val.type_id = args[0].type_id;
            cos_val.ssa = cv;
            const uint32_t align = std::max(1u, (x->bit_size / 8u) * x->num_components);
            if (!lower_store(args[1].ptr, cos_val, align)) return false;
            out.ssa = sv;
            return true;
        }
        if (inst.type_id < cur_mod_->types.size() &&
            cur_mod_->types[inst.type_id].kind == TypeKind::Struct &&
            cur_mod_->types[inst.type_id].fields.size() >= 2) {
            out.is_agg = true;
            AirVal f0, f1;
            f0.type_id = cur_mod_->types[inst.type_id].fields[0]; f0.ssa = sv;
            f1.type_id = cur_mod_->types[inst.type_id].fields[1]; f1.ssa = cv;
            out.agg = {f0, f1};
            return true;
        }
        out.ssa = sv;
        return true;
    }
    if (starts_with(op, "air.modf.") && a0()) {
        nir_def *x = a0();
        const uint32_t bs = x->bit_size;
        nir_def *intpart = nir_ftrunc(&b_, x);
        nir_def *inf_bits = (bs == 16) ? nir_imm_intN_t(&b_, 0x7C00u, 16)
                                       : nir_imm_int(&b_, 0x7F800000);
        nir_def *sign_mask = (bs == 16) ? nir_imm_intN_t(&b_, 0x8000u, 16)
                                        : nir_imm_int(&b_, static_cast<int>(0x80000000u));
        nir_def *signed_zero = nir_iand(&b_, x, sign_mask);
        nir_def *is_inf = nir_feq(&b_, nir_fabs(&b_, x), inf_bits);
        nir_def *fracpart = nir_bcsel(&b_, is_inf, signed_zero, nir_fsub(&b_, x, intpart));
        if (args.size() >= 2 && args[1].is_ptr) {
            AirVal iv;
            iv.type_id = args[0].type_id;
            iv.ssa = intpart;
            const uint32_t align = std::max(1u, (bs / 8u) * x->num_components);
            if (!lower_store(args[1].ptr, iv, align)) return false;
            out.ssa = fracpart;
            return true;
        }
        if (inst.type_id < cur_mod_->types.size() &&
            cur_mod_->types[inst.type_id].kind == TypeKind::Struct &&
            cur_mod_->types[inst.type_id].fields.size() >= 2) {
            out.is_agg = true;
            AirVal f0, f1;
            f0.type_id = cur_mod_->types[inst.type_id].fields[0]; f0.ssa = fracpart;
            f1.type_id = cur_mod_->types[inst.type_id].fields[1]; f1.ssa = intpart;
            out.agg = {f0, f1};
            return true;
        }
        out.ssa = fracpart;
        return true;
    }
    if ((starts_with(op, "air.exp2.") || starts_with(op, "llvm.exp2.")) && a0()) {
        out.ssa = nir_fexp2(&b_, a0());
        return true;
    }
    if ((starts_with(op, "air.exp.") || starts_with(op, "llvm.exp.")) && a0()) {
        out.ssa = nir_fexp2(&b_, nir_fmul_imm(&b_, a0(), 1.4426950408889634));
        return true;
    }
    if (starts_with(op, "air.exp10.") && a0()) {
        out.ssa = nir_fexp2(&b_, nir_fmul_imm(&b_, a0(), 3.3219280948873623));
        return true;
    }
    if ((starts_with(op, "air.log2.") || starts_with(op, "llvm.log2.")) && a0()) {
        out.ssa = nir_flog2(&b_, a0());
        return true;
    }
    if ((starts_with(op, "air.log.") || starts_with(op, "llvm.log.")) && a0()) {
        out.ssa = nir_fmul_imm(&b_, nir_flog2(&b_, a0()), 0.6931471805599453);
        return true;
    }
    if (starts_with(op, "air.log10.") && a0()) {
        out.ssa = nir_fmul_imm(&b_, nir_flog2(&b_, a0()), 0.3010299956639812);
        return true;
    }
    if ((starts_with(op, "air.powr.") || starts_with(op, "air.fast_powr.") || starts_with(op, "air.native_powr.")) && a0() && a1()) {
        /* Gen8 native half SFU (ir3.h:1586): hlog2/hexp2 exist natively; keep half powr in 16-bit
         * when allow_fp16 is set so zero cov.f16f32/cov.f32f16 round-trips are emitted. */
        nir_def *x = a0(), *y = a1();
        const uint32_t bs = x->bit_size;
        const unsigned nc = x->num_components;
        const uint32_t cbs = (opts_.allow_fp16 && bs == 16u && y->bit_size == 16u) ? 16u : 32u;
        nir_def *xc_all = (bs == cbs) ? x : nir_f2fN(&b_, x, cbs);
        nir_def *yc_all = (y->bit_size == cbs) ? y : nir_f2fN(&b_, y, cbs);
        nir_def *zero_c = nir_imm_floatN_t(&b_, 0.0, cbs);
        nir_def *one_c = nir_imm_floatN_t(&b_, 1.0, cbs);
        nir_def *ch[16];
        const unsigned n = (nc > 0u && nc <= 16u) ? nc : 1u;
        for (unsigned c = 0u; c < n; ++c) {
            nir_def *xc = (n == 1u) ? xc_all : nir_channel(&b_, xc_all, c);
            nir_def *yc = (yc_all->num_components == 1u) ? yc_all : nir_channel(&b_, yc_all, (yc_all->num_components > c) ? c : 0u);
            nir_def *le_zero = nir_fge(&b_, zero_c, xc);
            nir_def *y_zero = nir_feq(&b_, yc, zero_c);
            nir_def *safe_x = nir_bcsel(&b_, le_zero, one_c, xc);
            nir_def *pow_v = nir_fexp2(&b_, nir_fmul(&b_, yc, nir_flog2(&b_, safe_x)));
            ch[c] = nir_bcsel(&b_, le_zero, nir_bcsel(&b_, y_zero, one_c, zero_c), pow_v);
        }
        nir_def *res_c = (n == 1u) ? ch[0] : nir_vec(&b_, ch, n);
        out.ssa = (bs == cbs) ? res_c : nir_f2fN(&b_, res_c, bs);
        return true;
    }
    if ((starts_with(op, "air.pow.") || starts_with(op, "air.fast_pow.") ||
         starts_with(op, "llvm.pow.")) && a0() && a1()) {
        /* Gen8 native half SFU (ir3.h:1586): keep half pow in 16-bit (hlog2/hmul/hexp2) when allow_fp16 is set. */
        nir_def *x = a0(), *y = a1();
        const uint32_t bs = x->bit_size;
        const unsigned nc = x->num_components;
        const uint32_t cbs = (opts_.allow_fp16 && bs == 16u && y->bit_size == 16u) ? 16u : 32u;
        nir_def *xc_all = (bs == cbs) ? x : nir_f2fN(&b_, x, cbs);
        nir_def *yc_all = (y->bit_size == cbs) ? y : nir_f2fN(&b_, y, cbs);
        nir_def *zero_c = nir_imm_floatN_t(&b_, 0.0, cbs);
        nir_def *one_c = nir_imm_floatN_t(&b_, 1.0, cbs);
        nir_def *half_c = nir_imm_floatN_t(&b_, 0.5, cbs);
        nir_def *nan_c = nir_imm_floatN_t(&b_, std::numeric_limits<double>::quiet_NaN(), cbs);
        nir_def *ch[16];
        const unsigned n = (nc > 0u && nc <= 16u) ? nc : 1u;
        for (unsigned c = 0u; c < n; ++c) {
            nir_def *xc = (n == 1u) ? xc_all : nir_channel(&b_, xc_all, c);
            nir_def *yc = (yc_all->num_components == 1u) ? yc_all : nir_channel(&b_, yc_all, (yc_all->num_components > c) ? c : 0u);
            nir_def *abs_x = nir_fabs(&b_, xc);
            nir_def *x_zero = nir_feq(&b_, abs_x, zero_c);
            nir_def *y_zero = nir_feq(&b_, yc, zero_c);
            nir_def *safe_abs_x = nir_bcsel(&b_, x_zero, one_c, abs_x);
            nir_def *raw_mag = nir_fexp2(&b_, nir_fmul(&b_, yc, nir_flog2(&b_, safe_abs_x)));
            nir_def *mag = nir_bcsel(&b_, x_zero, nir_bcsel(&b_, y_zero, one_c, zero_c), raw_mag);
            nir_def *is_neg = nir_flt(&b_, xc, zero_c);
            nir_def *is_int = nir_feq(&b_, yc, nir_ftrunc(&b_, yc));
            nir_def *half_y = nir_fmul(&b_, yc, half_c);
            nir_def *is_odd = nir_fneu(&b_, half_y, nir_ftrunc(&b_, half_y));
            nir_def *neg_res = nir_bcsel(&b_, is_int, nir_bcsel(&b_, is_odd, nir_fneg(&b_, mag), mag), nan_c);
            ch[c] = nir_bcsel(&b_, is_neg, neg_res, mag);
        }
        nir_def *res_c = (n == 1u) ? ch[0] : nir_vec(&b_, ch, n);
        out.ssa = (bs == cbs) ? res_c : nir_f2fN(&b_, res_c, bs);
        return true;
    }
    if (starts_with(op, "air.fmod.") && a0() && a1()) {
        out.ssa = nir_frem(&b_, a0(), a1());
        return true;
    }
    if (starts_with(op, "air.step.") && a0() && a1()) {
        const uint32_t bs = a0()->bit_size;
        out.ssa = nir_bcsel(&b_, nir_flt(&b_, a1(), a0()),
                            nir_imm_floatN_t(&b_, 0.0, bs), nir_imm_floatN_t(&b_, 1.0, bs));
        return true;
    }
    if (starts_with(op, "air.smoothstep.") && a0() && a1() && a2()) {
        const uint32_t bs = a0()->bit_size;
        nir_def *t = nir_fsat(&b_, nir_fdiv(&b_, nir_fsub(&b_, a2(), a0()), nir_fsub(&b_, a1(), a0())));
        nir_def *t2 = nir_fmul(&b_, t, t);
        nir_def *f = nir_fsub(&b_, nir_imm_floatN_t(&b_, 3.0, bs),
                              nir_fmul(&b_, nir_imm_floatN_t(&b_, 2.0, bs), t));
        out.ssa = nir_fmul(&b_, t2, f);
        return true;
    }
    if (starts_with(op, "air.isnan.") && a0()) {
        out.ssa = nir_fneu(&b_, a0(), a0());
        return true;
    }
    if (starts_with(op, "air.isinf.") && a0()) {
        const uint32_t bs = a0()->bit_size;
        nir_def *inf = (bs == 16) ? nir_imm_intN_t(&b_, 0x7C00u, 16)
                                  : nir_imm_int(&b_, 0x7F800000);
        out.ssa = nir_feq(&b_, nir_fabs(&b_, a0()), inf);
        return true;
    }
    if (starts_with(op, "air.isfinite.") && a0()) {
        const uint32_t bs = a0()->bit_size;
        nir_def *inf = (bs == 16) ? nir_imm_intN_t(&b_, 0x7C00u, 16)
                                  : nir_imm_int(&b_, 0x7F800000);
        out.ssa = nir_flt(&b_, nir_fabs(&b_, a0()), inf);
        return true;
    }
    // Integer min/max/abs/bitops
    if ((starts_with(op, "air.max.s.") || starts_with(op, "llvm.smax.")) && a0() && a1()) {
        out.ssa = nir_imax(&b_, a0(), a1()); return true;
    }
    if ((starts_with(op, "air.max.u.") || starts_with(op, "llvm.umax.")) && a0() && a1()) {
        out.ssa = nir_umax(&b_, a0(), a1()); return true;
    }
    if ((starts_with(op, "air.min.s.") || starts_with(op, "llvm.smin.")) && a0() && a1()) {
        out.ssa = nir_imin(&b_, a0(), a1()); return true;
    }
    if ((starts_with(op, "air.min.u.") || starts_with(op, "llvm.umin.")) && a0() && a1()) {
        out.ssa = nir_umin(&b_, a0(), a1()); return true;
    }
    if ((starts_with(op, "air.abs.s.") || starts_with(op, "llvm.abs.")) && a0()) {
        out.ssa = nir_iabs(&b_, a0()); return true;
    }
    if (starts_with(op, "air.abs.u.") && a0()) {
        out.ssa = a0(); return true;
    }
    if (starts_with(op, "air.abs_diff.s.") && a0() && a1()) {
        // Two's-complement modulo-2^N (imax(a,b) - imin(a,b)) yields exact unsigned |a - b| in [0, 2^N - 1].
        out.ssa = nir_isub(&b_, nir_imax(&b_, a0(), a1()), nir_imin(&b_, a0(), a1()));
        return true;
    }
    if (starts_with(op, "air.abs_diff.u.") && a0() && a1()) {
        out.ssa = nir_isub(&b_, nir_umax(&b_, a0(), a1()), nir_umin(&b_, a0(), a1()));
        return true;
    }
    if (starts_with(op, "air.abs_diff.u.") && a0() && a1()) {
        out.ssa = nir_isub(&b_, nir_umax(&b_, a0(), a1()), nir_umin(&b_, a0(), a1()));
        return true;
    }
    if (starts_with(op, "air.abs_diff.s.") && a0() && a1()) {
        out.ssa = nir_isub(&b_, nir_imax(&b_, a0(), a1()), nir_imin(&b_, a0(), a1()));
        return true;
    }
    if ((starts_with(op, "air.clz.") || starts_with(op, "llvm.ctlz.")) && a0()) {
        nir_def *v = a0();
        const uint32_t bs = v->bit_size;
        if (bs == 64) {
            nir_def *lo = nir_unpack_64_2x32_split_x(&b_, v);
            nir_def *hi = nir_unpack_64_2x32_split_y(&b_, v);
            nir_def *clz_hi = nir_isub(&b_, nir_imm_int(&b_, 31), nir_ufind_msb(&b_, hi));
            nir_def *clz_lo = nir_iadd_imm(&b_, nir_isub(&b_, nir_imm_int(&b_, 31), nir_ufind_msb(&b_, lo)), 32);
            out.ssa = nir_u2u64(&b_, nir_bcsel(&b_, nir_ieq_imm(&b_, hi, 0), clz_lo, clz_hi));
        } else {
            nir_def *v32 = (bs == 32) ? v : (bs == 1 ? nir_b2i32(&b_, v) : nir_u2u32(&b_, v));
            nir_def *r32 = nir_isub(&b_, nir_imm_int(&b_, static_cast<int>(bs) - 1), nir_ufind_msb(&b_, v32));
            out.ssa = (bs == 32) ? r32 : (bs == 1 ? nir_ine_imm(&b_, r32, 0) : nir_u2uN(&b_, r32, bs));
        }
        return true;
    }
    if ((starts_with(op, "air.ctz.") || starts_with(op, "llvm.cttz.")) && a0()) {
        nir_def *v = a0();
        const uint32_t bs = v->bit_size;
        if (bs == 64) {
            nir_def *lo = nir_unpack_64_2x32_split_x(&b_, v);
            nir_def *hi = nir_unpack_64_2x32_split_y(&b_, v);
            nir_def *lsb_lo = nir_find_lsb(&b_, lo);
            nir_def *lsb_hi = nir_bcsel(&b_, nir_ieq_imm(&b_, hi, 0),
                                        nir_imm_int(&b_, 64), nir_iadd_imm(&b_, nir_find_lsb(&b_, hi), 32));
            out.ssa = nir_u2u64(&b_, nir_bcsel(&b_, nir_ieq_imm(&b_, lo, 0), lsb_hi, lsb_lo));
        } else {
            nir_def *v32 = (bs == 32) ? v : (bs == 1 ? nir_b2i32(&b_, v) : nir_u2u32(&b_, v));
            nir_def *r32 = nir_bcsel(&b_, nir_ieq_imm(&b_, v32, 0),
                                     nir_imm_int(&b_, static_cast<int>(bs)), nir_find_lsb(&b_, v32));
            out.ssa = (bs == 32) ? r32 : (bs == 1 ? nir_ine_imm(&b_, r32, 0) : nir_u2uN(&b_, r32, bs));
        }
        return true;
    }
    if ((starts_with(op, "air.popcount.") || starts_with(op, "llvm.ctpop.")) && a0()) {
        nir_def *v = a0();
        const uint32_t bs = v->bit_size;
        if (bs == 64) {
            nir_def *lo = nir_unpack_64_2x32_split_x(&b_, v);
            nir_def *hi = nir_unpack_64_2x32_split_y(&b_, v);
            out.ssa = nir_u2u64(&b_, nir_iadd(&b_, nir_bit_count(&b_, lo), nir_bit_count(&b_, hi)));
        } else {
            nir_def *v32 = (bs == 32) ? v : (bs == 1 ? nir_b2i32(&b_, v) : nir_u2u32(&b_, v));
            nir_def *r32 = nir_bit_count(&b_, v32);
            out.ssa = (bs == 32) ? r32 : (bs == 1 ? nir_ine_imm(&b_, r32, 0) : nir_u2uN(&b_, r32, bs));
        }
        return true;
    }
    if ((starts_with(op, "air.reverse_bits.") || starts_with(op, "llvm.bitreverse.")) && a0()) {
        nir_def *v = a0();
        const uint32_t bs = v->bit_size;
        if (bs == 64) {
            nir_def *lo = nir_unpack_64_2x32_split_x(&b_, v);
            nir_def *hi = nir_unpack_64_2x32_split_y(&b_, v);
            out.ssa = nir_pack_64_2x32_split(&b_, nir_bitfield_reverse(&b_, hi), nir_bitfield_reverse(&b_, lo));
        } else {
            nir_def *v32 = (bs == 32) ? v : (bs == 1 ? nir_b2i32(&b_, v) : nir_u2u32(&b_, v));
            nir_def *r32 = nir_bitfield_reverse(&b_, v32);
            if (bs < 32) r32 = nir_ushr_imm(&b_, r32, static_cast<int>(32 - bs));
            out.ssa = (bs == 32) ? r32 : (bs == 1 ? nir_ine_imm(&b_, r32, 0) : nir_u2uN(&b_, r32, bs));
        }
        return true;
    }
    if (starts_with(op, "llvm.bswap.") && a0()) {
        nir_def *x = a0();
        if (x->bit_size == 32) {
            nir_def *b0 = nir_ishl_imm(&b_, nir_iand_imm(&b_, x, 0x000000FF), 24);
            nir_def *b1 = nir_ishl_imm(&b_, nir_iand_imm(&b_, x, 0x0000FF00), 8);
            nir_def *b2 = nir_ushr_imm(&b_, nir_iand_imm(&b_, x, 0x00FF0000), 8);
            nir_def *b3 = nir_ushr_imm(&b_, x, 24);
            out.ssa = nir_ior(&b_, nir_ior(&b_, b0, b1), nir_ior(&b_, b2, b3));
            return true;
        }
        if (x->bit_size == 16) {
            out.ssa = nir_ior(&b_, nir_ishl_imm(&b_, x, 8), nir_ushr_imm(&b_, x, 8));
            return true;
        }
    }
    if (starts_with(op, "air.mul24.") && a0() && a1()) {
        out.ssa = contains(op, ".s.") ? nir_imul24(&b_, a0(), a1()) : nir_umul24(&b_, a0(), a1());
        return true;
    }
    if (starts_with(op, "air.mad24.") && a0() && a1() && a2()) {
        nir_def *p = contains(op, ".s.") ? nir_imul24(&b_, a0(), a1()) : nir_umul24(&b_, a0(), a1());
        out.ssa = nir_iadd(&b_, p, a2());
        return true;
    }
    // Boolean vector horizontal reductions: air.all.* / air.any.*
    if ((starts_with(op, "air.all.") || starts_with(op, "air.any.")) && a0()) {
        nir_def *v = a0();
        const bool is_all = starts_with(op, "air.all.");
        nir_def *acc = nir_channel(&b_, v, 0);
        if (acc->bit_size != 1) acc = nir_ine_imm(&b_, acc, 0);
        for (unsigned ci = 1; ci < v->num_components; ++ci) {
            nir_def *ch = nir_channel(&b_, v, ci);
            if (ch->bit_size != 1) ch = nir_ine_imm(&b_, ch, 0);
            acc = is_all ? nir_iand(&b_, acc, ch) : nir_ior(&b_, acc, ch);
        }
        out.ssa = acc;
        return true;
    }
    // Bit rotation: air.rotate.* (left rotate by s mod bit_size)
    if (starts_with(op, "air.rotate.") && a0() && a1()) {
        nir_def *v = a0();
        const uint32_t w = v->bit_size;
        nir_def *s = nir_iand_imm(&b_, as_u32(a1()), static_cast<int>(w - 1));
        nir_def *inv_s = nir_iand_imm(&b_, nir_isub(&b_, nir_imm_int(&b_, static_cast<int>(w)), s), static_cast<int>(w - 1));
        out.ssa = nir_ior(&b_, nir_ishl(&b_, v, s), nir_ushr(&b_, v, inv_s));
        return true;
    }
    // Scaling by power of 2: air.ldexp.* / air.fast_ldexp.*
    // Split exponent into 3 strictly normal/finite factors so exp2(e) never prematurely
    // overflows (e >= 128 for FP32 / e >= 16 for FP16) or produces NaN on 0*Inf / Inf*0!
    if (starts_with(op, "air.ldexp.") && a0() && a1()) {
        nir_def *x = a0();
        nir_def *ei = a1();
        nir_def *e32 = (ei->bit_size == 1) ? nir_b2i32(&b_, ei) : nir_i2i32(&b_, ei);
        const uint32_t bs = x->bit_size;
        const int step_min = (bs == 16u) ? -14 : -126;
        const int step_max = (bs == 16u) ?  15 :  127;
        const int total_lim = (bs == 16u) ? 42 : 278;
        nir_def *ec = nir_imin(&b_, nir_imax(&b_, e32, nir_imm_int(&b_, -total_lim)), nir_imm_int(&b_, total_lim));
        nir_def *e1 = nir_imin(&b_, nir_imax(&b_, ec, nir_imm_int(&b_, step_min)), nir_imm_int(&b_, step_max));
        nir_def *r1 = nir_isub(&b_, ec, e1);
        nir_def *e2 = nir_imin(&b_, nir_imax(&b_, r1, nir_imm_int(&b_, step_min)), nir_imm_int(&b_, step_max));
        nir_def *e3 = nir_isub(&b_, r1, e2);
        nir_def *s1 = nir_fexp2(&b_, nir_i2fN(&b_, e1, bs));
        nir_def *s2 = nir_fexp2(&b_, nir_i2fN(&b_, e2, bs));
        nir_def *s3 = nir_fexp2(&b_, nir_i2fN(&b_, e3, bs));
        out.ssa = nir_fmul(&b_, nir_fmul(&b_, nir_fmul(&b_, x, s1), s2), s3);
        return true;
    }
    // Hyperbolic math: air.tanh.* / air.sinh.* / air.cosh.* (covers air.fast_* variants)
    if (starts_with(op, "air.tanh.") && a0()) {
        nir_def *x = a0();
        const uint32_t bs = x->bit_size;
        nir_def *ax = nir_fabs(&b_, x);
        // Overflow-free identity for both FP16 and FP32: tanh(x) = sign(x) * (1 - exp(-2|x|)) / (1 + exp(-2|x|))
        nir_def *e = nir_fexp2(&b_, nir_fmul(&b_, ax, nir_imm_floatN_t(&b_, -2.8853900817779268, bs)));
        nir_def *one = nir_imm_floatN_t(&b_, 1.0, bs);
        nir_def *r = nir_fdiv(&b_, nir_fsub(&b_, one, e), nir_fadd(&b_, one, e));
        out.ssa = nir_bcsel(&b_, nir_flt(&b_, x, nir_imm_floatN_t(&b_, 0.0, bs)), nir_fneg(&b_, r), r);
        return true;
    }
    if ((starts_with(op, "air.sinh.") || starts_with(op, "air.cosh.")) && a0()) {
        nir_def *x = a0();
        const uint32_t bs = x->bit_size;
        nir_def *kx = nir_fmul(&b_, x, nir_imm_floatN_t(&b_, 1.4426950408889634, bs));
        nir_def *m1 = nir_imm_floatN_t(&b_, -1.0, bs);
        // 0.5 * exp(x) = exp2(log2(e)*x - 1) avoids premature overflow by 1 extra exponent bit
        nir_def *ep = nir_fexp2(&b_, nir_fadd(&b_, kx, m1));
        nir_def *em = nir_fexp2(&b_, nir_fadd(&b_, nir_fneg(&b_, kx), m1));
        out.ssa = starts_with(op, "air.sinh.") ? nir_fsub(&b_, ep, em) : nir_fadd(&b_, ep, em);
        return true;
    }
    // Bitfield extract & insert: air.extract_bits.{u,s}.* / air.insert_bits.*
    if ((starts_with(op, "air.extract_bits.u.") || starts_with(op, "air.extract_bits.s.")) &&
        a0() && a1() && a2() && a0()->bit_size <= 32) {
        const bool is_signed = starts_with(op, "air.extract_bits.s.");
        nir_def *v = a0();
        const uint32_t orig_bs = v->bit_size;
        nir_def *v32 = (orig_bs == 32) ? v
                     : (orig_bs == 1)  ? nir_b2i32(&b_, v)
                     : (is_signed ? nir_i2i32(&b_, v) : nir_u2u32(&b_, v));
        nir_def *off = as_u32(a1());
        nir_def *bits = as_u32(a2());
        // Shift-based extraction works cleanly on Adreno 740 without needing has_bfe/nir_op_ubfe:
        nir_def *shl_amt = nir_isub(&b_, nir_imm_int(&b_, 32), nir_iadd(&b_, off, bits));
        nir_def *shr_amt = nir_isub(&b_, nir_imm_int(&b_, 32), bits);
        nir_def *shifted = nir_ishl(&b_, v32, shl_amt);
        nir_def *ext_nz = is_signed ? nir_ishr(&b_, shifted, shr_amt) : nir_ushr(&b_, shifted, shr_amt);
        nir_def *ext = nir_bcsel(&b_, nir_ieq_imm(&b_, bits, 0), nir_imm_int(&b_, 0), ext_nz);
        out.ssa = (orig_bs == 32) ? ext
                : (orig_bs == 1)  ? nir_ine_imm(&b_, ext, 0)
                : (is_signed ? nir_i2iN(&b_, ext, orig_bs) : nir_u2uN(&b_, ext, orig_bs));
        return true;
    }
    if (starts_with(op, "air.insert_bits.") && args.size() >= 4 &&
        a0() && a1() && a2() && args[3].ssa && a0()->bit_size >= 8 && a0()->bit_size <= 32) {
        out.ssa = nir_bitfield_insert(&b_, a0(), a1(), as_u32(a2()), as_u32(args[3].ssa));
        return true;
    }
    // Inverse trig: air.atan.* / air.atan2.* / air.asin.* / air.acos.* (covers fast_* variants)
    auto build_atan = [&](nir_def *x) -> nir_def * {
        const uint32_t bs = x->bit_size;
        nir_def *ax = nir_fabs(&b_, x);
        nir_def *gt1 = nir_flt(&b_, nir_imm_floatN_t(&b_, 1.0, bs), ax);
        nir_def *t = nir_bcsel(&b_, gt1, nir_frcp(&b_, ax), ax);
        nir_def *t2 = nir_fmul(&b_, t, t);
        // Abramowitz-Stegun minimax polynomial for atan(t) on [0, 1]
        nir_def *p = nir_fmad(&b_, t2, nir_imm_floatN_t(&b_, -0.013480470, bs), nir_imm_floatN_t(&b_, 0.057477314, bs));
        p = nir_fmad(&b_, p, t2, nir_imm_floatN_t(&b_, -0.121239071, bs));
        p = nir_fmad(&b_, p, t2, nir_imm_floatN_t(&b_, 0.195635925, bs));
        p = nir_fmad(&b_, p, t2, nir_imm_floatN_t(&b_, -0.332994597, bs));
        p = nir_fmad(&b_, p, t2, nir_imm_floatN_t(&b_, 0.999995630, bs));
        nir_def *r = nir_fmul(&b_, t, p);
        r = nir_bcsel(&b_, gt1, nir_fsub(&b_, nir_imm_floatN_t(&b_, 1.5707963267948966, bs), r), r);
        return nir_bcsel(&b_, nir_flt(&b_, x, nir_imm_floatN_t(&b_, 0.0, bs)), nir_fneg(&b_, r), r);
    };
    if (starts_with(op, "air.atan.") && a0()) {
        out.ssa = build_atan(a0());
        return true;
    }
    if (starts_with(op, "air.atan2.") && a0() && a1()) {
        nir_def *y = a0();
        nir_def *x = a1();
        const uint32_t bs = y->bit_size;
        nir_def *zero = nir_imm_floatN_t(&b_, 0.0, bs);
        nir_def *pi = nir_imm_floatN_t(&b_, 3.1415926535897932, bs);
        nir_def *hpi = nir_imm_floatN_t(&b_, 1.5707963267948966, bs);
        nir_def *ax = nir_fabs(&b_, x);
        nir_def *ay = nir_fabs(&b_, y);
        nir_def *mn = nir_fmin(&b_, ax, ay);
        nir_def *mx = nir_fmax(&b_, ax, ay);
        nir_def *mx_zero = nir_feq(&b_, mx, zero);
        nir_def *safe_mx = nir_bcsel(&b_, mx_zero, nir_imm_floatN_t(&b_, 1.0, bs), mx);
        nir_def *ratio = nir_bcsel(&b_, mx_zero, zero, nir_fdiv(&b_, mn, safe_mx));
        nir_def *r = build_atan(ratio);
        r = nir_bcsel(&b_, nir_flt(&b_, ax, ay), nir_fsub(&b_, hpi, r), r);
        r = nir_bcsel(&b_, nir_flt(&b_, x, zero), nir_fsub(&b_, pi, r), r);
        out.ssa = nir_bcsel(&b_, nir_flt(&b_, y, zero), nir_fneg(&b_, r), r);
        return true;
    }
    if (starts_with(op, "air.asin.") && a0()) {
        nir_def *x = a0();
        const uint32_t bs = x->bit_size;
        nir_def *denom = nir_fsqrt(&b_, nir_fmax(&b_, nir_fsub(&b_, nir_imm_floatN_t(&b_, 1.0, bs), nir_fmul(&b_, x, x)),
                                                 nir_imm_floatN_t(&b_, 1e-20, bs)));
        out.ssa = build_atan(nir_fdiv(&b_, x, denom));
        return true;
    }
    if (starts_with(op, "air.acos.") && a0()) {
        nir_def *x = a0();
        const uint32_t bs = x->bit_size;
        nir_def *denom = nir_fsqrt(&b_, nir_fmax(&b_, nir_fsub(&b_, nir_imm_floatN_t(&b_, 1.0, bs), nir_fmul(&b_, x, x)),
                                                 nir_imm_floatN_t(&b_, 1e-20, bs)));
        out.ssa = nir_fsub(&b_, nir_imm_floatN_t(&b_, 1.5707963267948966, bs), build_atan(nir_fdiv(&b_, x, denom)));
        return true;
    }
    // Complete WebGL / WebGPU (ANGLE-Metal & Dawn-Metal) SIMD / Subgroup & Quad operations:
    auto apply_per_comp = [&](nir_def *v, const std::function<nir_def *(nir_def *)> &fn_c) -> nir_def * {
        nir_def *lanes[16];
        const unsigned nc = std::min<unsigned>(v->num_components, 16u);
        for (unsigned ci = 0; ci < nc; ++ci) {
            lanes[ci] = fn_c(nir_channel(&b_, v, ci));
        }
        return (nc == 1) ? lanes[0] : nir_vec(&b_, lanes, nc);
    };
    // 1. Subgroup reductions: simd_{sum,product,min,max,and,or,xor} & quad_{sum,product,min,max,and,or,xor}
    if ((starts_with(op, "air.simd_sum.") || starts_with(op, "air.simd_product.") ||
         starts_with(op, "air.simd_min.") || starts_with(op, "air.simd_max.") ||
         starts_with(op, "air.simd_and.") || starts_with(op, "air.simd_or.") ||
         starts_with(op, "air.simd_xor.") ||
         starts_with(op, "air.quad_sum.") || starts_with(op, "air.quad_product.") ||
         starts_with(op, "air.quad_min.") || starts_with(op, "air.quad_max.") ||
         starts_with(op, "air.quad_and.") || starts_with(op, "air.quad_or.") ||
         starts_with(op, "air.quad_xor.")) && a0()) {
        meta_.uses_subgroups = true;
        nir_def *v = a0();
        const bool is_quad = starts_with(op, "air.quad_");
        const bool is_fp = contains(op, "f32") || contains(op, "f16");
        const bool is_s = contains(op, ".s.");
        nir_op rop = nir_op_iadd;
        if (contains(op, "_sum."))          rop = is_fp ? nir_op_fadd : nir_op_iadd;
        else if (contains(op, "_product.")) rop = is_fp ? nir_op_fmul : nir_op_imul;
        else if (contains(op, "_min."))     rop = is_fp ? nir_op_fmin : (is_s ? nir_op_imin : nir_op_umin);
        else if (contains(op, "_max."))     rop = is_fp ? nir_op_fmax : (is_s ? nir_op_imax : nir_op_umax);
        else if (contains(op, "_and."))     rop = nir_op_iand;
        else if (contains(op, "_or."))      rop = nir_op_ior;
        else if (contains(op, "_xor."))     rop = nir_op_ixor;
        struct _nir_reduce_indices ridx{};
        ridx.reduction_op = static_cast<unsigned>(rop);
        ridx.cluster_size = is_quad ? 4u : 0u;
        out.ssa = apply_per_comp(v, [&](nir_def *c) { return _nir_build_reduce(&b_, c, ridx); });
        return true;
    }
    // 2. Subgroup prefix scans: simd_prefix_{inclusive,exclusive}_{sum,product}
    if ((starts_with(op, "air.simd_prefix_inclusive_sum.") ||
         starts_with(op, "air.simd_prefix_exclusive_sum.") ||
         starts_with(op, "air.simd_prefix_inclusive_product.") ||
         starts_with(op, "air.simd_prefix_exclusive_product.")) && a0()) {
        meta_.uses_subgroups = true;
        nir_def *v = a0();
        const bool is_inc = contains(op, "_inclusive_");
        const bool is_prod = contains(op, "_product.");
        const bool is_fp = contains(op, "f32") || contains(op, "f16");
        const nir_op rop = is_prod ? (is_fp ? nir_op_fmul : nir_op_imul)
                                   : (is_fp ? nir_op_fadd : nir_op_iadd);
        if (is_inc) {
            struct _nir_inclusive_scan_indices sidx{};
            sidx.reduction_op = static_cast<unsigned>(rop);
            out.ssa = apply_per_comp(v, [&](nir_def *c) { return _nir_build_inclusive_scan(&b_, c, sidx); });
        } else {
            struct _nir_exclusive_scan_indices sidx{};
            sidx.reduction_op = static_cast<unsigned>(rop);
            out.ssa = apply_per_comp(v, [&](nir_def *c) { return _nir_build_exclusive_scan(&b_, c, sidx); });
        }
        return true;
    }
    // 3. Subgroup shuffles & broadcasts
    if (starts_with(op, "air.simd_shuffle.") && a0() && a1()) {
        meta_.uses_subgroups = true;
        nir_def *lane = as_u32(a1());
        out.ssa = apply_per_comp(a0(), [&](nir_def *c) { return _nir_build_shuffle(&b_, c, lane); });
        return true;
    }
    if (starts_with(op, "air.simd_shuffle_down.") && a0() && a1()) {
        meta_.uses_subgroups = true;
        nir_def *delta = as_u32(a1());
        out.ssa = apply_per_comp(a0(), [&](nir_def *c) { return _nir_build_shuffle_down(&b_, c, delta); });
        return true;
    }
    if (starts_with(op, "air.simd_shuffle_up.") && a0() && a1()) {
        meta_.uses_subgroups = true;
        nir_def *delta = as_u32(a1());
        out.ssa = apply_per_comp(a0(), [&](nir_def *c) { return _nir_build_shuffle_up(&b_, c, delta); });
        return true;
    }
    if (starts_with(op, "air.simd_shuffle_xor.") && a0() && a1()) {
        meta_.uses_subgroups = true;
        nir_def *mask = as_u32(a1());
        out.ssa = apply_per_comp(a0(), [&](nir_def *c) { return _nir_build_shuffle_xor(&b_, c, mask); });
        return true;
    }
    if ((starts_with(op, "air.simd_shuffle_and_fill_down.") || starts_with(op, "air.simd_shuffle_and_fill_up.")) &&
        a0() && a1() && a2()) {
        // MSL 3.x: simd_shuffle_and_fill_down/up(data, filling_data, delta [, modulo])
        meta_.uses_subgroups = true;
        const bool is_down = starts_with(op, "air.simd_shuffle_and_fill_down.");
        nir_def *inv = func_uses_sgm_ ? nir_iand_imm(&b_, nir_load_subgroup_invocation(&b_), 31)
                                      : nir_load_subgroup_invocation(&b_);
        nir_def *sg_base = func_uses_sgm_ ? nir_iand_imm(&b_, nir_load_subgroup_invocation(&b_), ~31)
                                          : nir_imm_int(&b_, 0);
        nir_def *mod = (args.size() >= 4 && args[3].ssa)
                           ? as_u32(args[3].ssa)
                           : (func_uses_sgm_ ? nir_imm_int(&b_, 32) : nir_load_subgroup_size(&b_));
        nir_def *mod_m1 = nir_iadd_imm(&b_, mod, -1);
        nir_def *chunk_base = nir_iadd(&b_, sg_base, nir_iand(&b_, inv, nir_inot(&b_, mod_m1)));
        nir_def *local = nir_iand(&b_, inv, mod_m1);
        nir_def *delta = as_u32(a2());
        nir_def *in_bounds = is_down ? nir_ult(&b_, nir_iadd(&b_, local, delta), mod)
                                     : nir_uge(&b_, local, delta);
        nir_def *primary_lane = nir_iadd(&b_, chunk_base,
                                         is_down ? nir_iadd(&b_, local, delta) : nir_isub(&b_, local, delta));
        nir_def *fill_lane = nir_iadd(&b_, chunk_base,
                                      is_down ? nir_isub(&b_, nir_iadd(&b_, local, delta), mod)
                                              : nir_iadd(&b_, nir_isub(&b_, local, delta), mod));
        nir_def *v_data = a0();
        nir_def *v_fill = a1();
        if (v_data->num_components == 1u) {
            nir_def *p = _nir_build_shuffle(&b_, v_data, primary_lane);
            nir_def *f = _nir_build_shuffle(&b_, v_fill, fill_lane);
            out.ssa = nir_bcsel(&b_, in_bounds, p, f);
        } else {
            nir_def *lanes[16];
            const unsigned nc = std::min<unsigned>(v_data->num_components, 16u);
            for (unsigned ci = 0; ci < nc; ++ci) {
                nir_def *p = _nir_build_shuffle(&b_, nir_channel(&b_, v_data, ci), primary_lane);
                nir_def *f = _nir_build_shuffle(&b_, nir_channel(&b_, v_fill, ci), fill_lane);
                lanes[ci] = nir_bcsel(&b_, in_bounds, p, f);
            }
            out.ssa = nir_vec(&b_, lanes, nc);
        }
        return true;
    }
    if ((starts_with(op, "air.simd_shuffle_rotate_down.") || starts_with(op, "air.simd_shuffle_rotate_up.")) &&
        a0() && a1()) {
        meta_.uses_subgroups = true;
        const bool is_down = starts_with(op, "air.simd_shuffle_rotate_down.");
        nir_def *inv = nir_load_subgroup_invocation(&b_);
        nir_def *sz_m1 = nir_iadd_imm(&b_, nir_load_subgroup_size(&b_), -1);
        nir_def *d = as_u32(a1());
        nir_def *target = nir_iand(&b_, is_down ? nir_iadd(&b_, inv, d) : nir_isub(&b_, inv, d), sz_m1);
        out.ssa = apply_per_comp(a0(), [&](nir_def *c) { return _nir_build_shuffle(&b_, c, target); });
        return true;
    }
    if (starts_with(op, "air.simd_broadcast.") && a0() && a1()) {
        meta_.uses_subgroups = true;
        nir_def *lane = as_u32(a1());
        out.ssa = apply_per_comp(a0(), [&](nir_def *c) { return _nir_build_read_invocation(&b_, c, lane); });
        return true;
    }
    if (starts_with(op, "air.simd_broadcast_first.") && a0()) {
        meta_.uses_subgroups = true;
        out.ssa = apply_per_comp(a0(), [&](nir_def *c) { return _nir_build_read_first_invocation(&b_, c); });
        return true;
    }
    // 4. Subgroup votes, ballot, active_threads_mask, elect
    if (op == "air.simd_all" && a0()) {
        meta_.uses_subgroups = true;
        nir_def *cond = (a0()->bit_size == 1) ? a0() : nir_ine_imm(&b_, a0(), 0);
        out.ssa = _nir_build_vote_all(&b_, 1, cond);
        return true;
    }
    if (op == "air.simd_any" && a0()) {
        meta_.uses_subgroups = true;
        nir_def *cond = (a0()->bit_size == 1) ? a0() : nir_ine_imm(&b_, a0(), 0);
        out.ssa = _nir_build_vote_any(&b_, 1, cond);
        return true;
    }
    if (starts_with(op, "air.simd_ballot") && a0()) {
        meta_.uses_subgroups = true;
        uint32_t dnc = 1, dbs = 64; bool dfp = false;
        get_vec_info(inst.type_id, dnc, dbs, dfp);
        nir_def *cond = (a0()->bit_size == 1) ? a0() : nir_ine_imm(&b_, a0(), 0);
        out.ssa = _nir_build_ballot(&b_, 1, dbs, cond);
        return true;
    }
    if (starts_with(op, "air.simd_active_threads_mask")) {
        meta_.uses_subgroups = true;
        uint32_t dnc = 1, dbs = 64; bool dfp = false;
        get_vec_info(inst.type_id, dnc, dbs, dfp);
        out.ssa = _nir_build_ballot(&b_, 1, dbs, nir_imm_true(&b_));
        return true;
    }
    if (op == "air.simd_is_first") {
        meta_.uses_subgroups = true;
        out.ssa = _nir_build_elect(&b_, 1);
        return true;
    }
    if (op == "air.simd_is_helper_thread") {
        nir_def *h = (entry_.stage == AirStage::Fragment)
                         ? nir_is_helper_invocation(&b_, 1)
                         : nir_imm_false(&b_);
        uint32_t dnc = 1, dbs = 1; bool dfp = false;
        get_vec_info(inst.type_id, dnc, dbs, dfp);
        out.ssa = (dbs == 1) ? h : nir_b2iN(&b_, h, dbs);
        return true;
    }
    if (starts_with(op, "air.is_uniform.") && a0()) {
        meta_.uses_subgroups = true;
        nir_def *v = a0();
        const unsigned nc = std::min<unsigned>(v->num_components, 16u);
        nir_def *all_eq = nullptr;
        for (unsigned ci = 0; ci < nc; ++ci) {
            nir_def *c = nir_channel(&b_, v, ci);
            if (c->bit_size == 1) c = nir_b2i32(&b_, c);
            nir_def *first = _nir_build_read_first_invocation(&b_, c);
            nir_def *eq = nir_ieq(&b_, c, first);
            all_eq = all_eq ? nir_iand(&b_, all_eq, eq) : eq;
        }
        nir_def *voted = _nir_build_vote_all(&b_, 1, all_eq ? all_eq : nir_imm_true(&b_));
        uint32_t dnc = 1, dbs = 1; bool dfp = false;
        get_vec_info(inst.type_id, dnc, dbs, dfp);
        out.ssa = (dbs == 1) ? voted : nir_b2iN(&b_, voted, dbs);
        return true;
    }
    if (starts_with(op, "air.get_simdgroup_size")) {
        meta_.uses_subgroups = true;
        out.ssa = cast_sysval_to_type(
            func_uses_sgm_ ? nir_imm_int(&b_, 32) : nir_load_subgroup_size(&b_),
            inst.type_id);
        return true;
    }
    // 5. Quad broadcast & shuffles (WebGPU quadSwap* / Dawn-Metal)
    if (starts_with(op, "air.quad_broadcast.") && a0() && a1()) {
        meta_.uses_subgroups = true;
        nir_def *qlane = as_u32(a1());
        out.ssa = apply_per_comp(a0(), [&](nir_def *c) { return _nir_build_quad_broadcast(&b_, c, qlane); });
        return true;
    }
    if (starts_with(op, "air.quad_shuffle.") && a0() && a1()) {
        meta_.uses_subgroups = true;
        nir_def *qlane = nir_iand_imm(&b_, as_u32(a1()), 3);
        uint64_t kl = 0;
        if (eval_const_u64(a1(), kl)) {
            out.ssa = apply_per_comp(a0(), [&](nir_def *c) { return _nir_build_quad_broadcast(&b_, c, qlane); });
        } else {
            nir_def *inv = nir_load_subgroup_invocation(&b_);
            nir_def *sg_lane = nir_ior(&b_, nir_iand_imm(&b_, inv, ~3), qlane);
            out.ssa = apply_per_comp(a0(), [&](nir_def *c) { return _nir_build_shuffle(&b_, c, sg_lane); });
        }
        return true;
    }
    if (starts_with(op, "air.quad_shuffle_xor.") && a0() && a1()) {
        meta_.uses_subgroups = true;
        uint64_t km = 0;
        if (eval_const_u64(a1(), km)) {
            if ((km & 3u) == 0u) {
                out.ssa = a0();
                return true;
            }
            if ((km & 3u) == 1u) {
                out.ssa = apply_per_comp(a0(), [&](nir_def *c) { return _nir_build_quad_swap_horizontal(&b_, c); });
                return true;
            }
            if ((km & 3u) == 2u) {
                out.ssa = apply_per_comp(a0(), [&](nir_def *c) { return _nir_build_quad_swap_vertical(&b_, c); });
                return true;
            }
            if ((km & 3u) == 3u) {
                out.ssa = apply_per_comp(a0(), [&](nir_def *c) { return _nir_build_quad_swap_diagonal(&b_, c); });
                return true;
            }
        }
        nir_def *inv = nir_load_subgroup_invocation(&b_);
        nir_def *sg_lane = nir_ixor(&b_, inv, nir_iand_imm(&b_, as_u32(a1()), 3));
        out.ssa = apply_per_comp(a0(), [&](nir_def *c) { return _nir_build_shuffle(&b_, c, sg_lane); });
        return true;
    }
    if ((starts_with(op, "air.quad_shuffle_down.") || starts_with(op, "air.quad_shuffle_up.")) && a0() && a1()) {
        meta_.uses_subgroups = true;
        const bool is_down = starts_with(op, "air.quad_shuffle_down.");
        nir_def *inv = nir_load_subgroup_invocation(&b_);
        nir_def *ql = nir_iand_imm(&b_, inv, 3);
        nir_def *d = as_u32(a1());
        nir_def *target = nir_iand_imm(&b_, is_down ? nir_iadd(&b_, ql, d) : nir_isub(&b_, ql, d), 3);
        nir_def *sg_lane = nir_ior(&b_, nir_iand_imm(&b_, inv, ~3), target);
        out.ssa = apply_per_comp(a0(), [&](nir_def *c) { return _nir_build_shuffle(&b_, c, sg_lane); });
        return true;
    }

    // Metal/AIR subgroup & quadgroup query intrinsics (air.get_simdgroup_index_in_threadgroup.i16/.i32, etc.)
    if (starts_with(op, "air.get_simdgroup_index_in_threadgroup") ||
        starts_with(op, "air.get_thread_index_in_simdgroup") ||
        starts_with(op, "air.get_threads_per_simdgroup") ||
        starts_with(op, "air.get_simdgroups_per_threadgroup") ||
        starts_with(op, "air.get_thread_index_in_quadgroup") ||
        starts_with(op, "air.get_quadgroup_index_in_threadgroup") ||
        starts_with(op, "air.get_threads_per_quadgroup") ||
        starts_with(op, "air.get_quadgroups_per_threadgroup")) {
        meta_.uses_subgroups = true;
        nir_def *res32 = nullptr;
        if (starts_with(op, "air.get_simdgroup_index_in_threadgroup")) {
            res32 = func_uses_sgm_ ? nir_ushr_imm(&b_, nir_load_local_invocation_index(&b_), 5)
                                   : nir_load_subgroup_id(&b_);
        } else if (starts_with(op, "air.get_thread_index_in_simdgroup")) {
            res32 = func_uses_sgm_ ? nir_iand_imm(&b_, nir_load_subgroup_invocation(&b_), 31)
                                   : nir_load_subgroup_invocation(&b_);
        } else if (starts_with(op, "air.get_threads_per_simdgroup")) {
            res32 = func_uses_sgm_ ? nir_imm_int(&b_, 32)
                                   : nir_load_subgroup_size(&b_);
        } else if (starts_with(op, "air.get_simdgroups_per_threadgroup")) {
            if (func_uses_sgm_) {
                nir_def *wgs = nir_load_workgroup_size(&b_);
                nir_def *tot = nir_imul(&b_, nir_channel(&b_, wgs, 0),
                                        nir_imul(&b_, nir_channel(&b_, wgs, 1), nir_channel(&b_, wgs, 2)));
                res32 = nir_ushr_imm(&b_, nir_iadd_imm(&b_, tot, 31), 5);
            } else {
                res32 = nir_load_num_subgroups(&b_);
            }
        } else if (starts_with(op, "air.get_thread_index_in_quadgroup")) {
            res32 = nir_iand_imm(&b_, nir_load_subgroup_invocation(&b_), 3);
        } else if (starts_with(op, "air.get_quadgroup_index_in_threadgroup")) {
            res32 = nir_ushr_imm(&b_, nir_load_local_invocation_index(&b_), 2);
        } else if (starts_with(op, "air.get_threads_per_quadgroup")) {
            res32 = nir_imm_int(&b_, 4);
        } else {
            nir_def *wgs = nir_load_workgroup_size(&b_);
            nir_def *tot = nir_imul(&b_, nir_channel(&b_, wgs, 0),
                                    nir_imul(&b_, nir_channel(&b_, wgs, 1), nir_channel(&b_, wgs, 2)));
            res32 = nir_ushr_imm(&b_, nir_iadd_imm(&b_, tot, 3), 2);
        }
        out.ssa = cast_sysval_to_type(res32, out.type_id);
        return true;
    }

    // OpenCL work-item intrinsics (air.get_global_id.i32, air.get_local_id.i32, etc.)
    if (starts_with(op, "air.get_global_id.") || starts_with(op, "air.get_local_id.") ||
        starts_with(op, "air.get_group_id.") || starts_with(op, "air.get_local_size.") ||
        starts_with(op, "air.get_enqueued_local_size.") || starts_with(op, "air.get_num_groups.") ||
        starts_with(op, "air.get_global_size.") || starts_with(op, "air.get_global_offset.") ||
        starts_with(op, "air.get_work_dim") || starts_with(op, "air.get_local_linear_id") ||
        starts_with(op, "air.get_global_linear_id")) {
        auto pick_dim = [&](nir_def *vec3, uint32_t oob_val) -> nir_def * {
            nir_def *d = as_u32(a0());
            nir_def *c0 = nir_channel(&b_, vec3, 0);
            nir_def *c1 = nir_channel(&b_, vec3, 1);
            nir_def *c2 = nir_channel(&b_, vec3, 2);
            nir_def *r = nir_imm_int(&b_, static_cast<int>(oob_val));
            r = nir_bcsel(&b_, nir_ieq_imm(&b_, d, 2), c2, r);
            r = nir_bcsel(&b_, nir_ieq_imm(&b_, d, 1), c1, r);
            r = nir_bcsel(&b_, nir_ieq_imm(&b_, d, 0), c0, r);
            return r;
        };
        nir_def *res32 = nullptr;
        static const bool s_cl_gid_imul32 = []() {
            const char *e = std::getenv("NM_AIR_GID_IMUL32");
            return e && e[0] == '1';
        }();
        if (starts_with(op, "air.get_global_id.")) {
            nir_def *wgid = nir_load_workgroup_id(&b_);
            nir_def *wgs = nir_load_workgroup_size(&b_);
            nir_def *base = s_cl_gid_imul32 ? nir_imul(&b_, wgid, wgs) : nir_umul24(&b_, wgid, wgs);
            nir_def *gid = nir_iadd(&b_, base, nir_load_local_invocation_id(&b_));
            res32 = pick_dim(gid, 0u);
        } else if (starts_with(op, "air.get_local_id.")) {
            res32 = pick_dim(nir_load_local_invocation_id(&b_), 0u);
        } else if (starts_with(op, "air.get_group_id.")) {
            res32 = pick_dim(nir_load_workgroup_id(&b_), 0u);
        } else if (starts_with(op, "air.get_local_size.") || starts_with(op, "air.get_enqueued_local_size.")) {
            res32 = pick_dim(nir_load_workgroup_size(&b_), 1u);
        } else if (starts_with(op, "air.get_num_groups.")) {
            res32 = pick_dim(nir_load_num_workgroups(&b_), 1u);
        } else if (starts_with(op, "air.get_global_size.")) {
            nir_def *nwg = nir_load_num_workgroups(&b_);
            nir_def *wgs = nir_load_workgroup_size(&b_);
            nir_def *gs = s_cl_gid_imul32 ? nir_imul(&b_, nwg, wgs) : nir_umul24(&b_, nwg, wgs);
            res32 = pick_dim(gs, 1u);
        } else if (starts_with(op, "air.get_global_offset.")) {
            res32 = nir_imm_int(&b_, 0);
        } else if (starts_with(op, "air.get_work_dim")) {
            res32 = nir_imm_int(&b_, 3);
        } else if (starts_with(op, "air.get_local_linear_id")) {
            res32 = nir_load_local_invocation_index(&b_);
        } else {
            nir_def *wgs = nir_load_workgroup_size(&b_);
            nir_def *gid = nir_iadd(&b_, nir_imul(&b_, nir_load_workgroup_id(&b_), wgs),
                                    nir_load_local_invocation_id(&b_));
            nir_def *gs = nir_imul(&b_, nir_load_num_workgroups(&b_), wgs);
            nir_def *gx = nir_channel(&b_, gid, 0);
            nir_def *gy = nir_channel(&b_, gid, 1);
            nir_def *gz = nir_channel(&b_, gid, 2);
            nir_def *sx = nir_channel(&b_, gs, 0);
            nir_def *sy = nir_channel(&b_, gs, 1);
            res32 = nir_iadd(&b_, gx, nir_imul(&b_, sx, nir_iadd(&b_, gy, nir_imul(&b_, sy, gz))));
        }
        const uint32_t rbw = (out.type_id < cur_mod_->types.size() && cur_mod_->types[out.type_id].bit_width)
                                 ? cur_mod_->types[out.type_id].bit_width : 32u;
        out.ssa = (rbw == 64u) ? nir_u2u64(&b_, res32) : res32;
        return true;
    }

    // 6. simdgroup_matrix_8x8 & simdgroup_async_copy_2d intrinsics (Apple7/MPS paths)
    if (op == "air.get_null_simdgroup_event" || starts_with(op, "air.get_null_simdgroup_event.")) {
        out.ssa = nir_imm_int64(&b_, 0);
        return true;
    }
    if ((op == "air.is_null_simdgroup_event" || starts_with(op, "air.is_null_simdgroup_event.")) && a0()) {
        out.ssa = nir_ieq_imm(&b_, a0(), 0);
        return true;
    }
    if (op == "air.wait_simdgroup_events" || starts_with(op, "air.wait_simdgroup_events.")) {
        // async_copy already executes synchronously per-simdgroup; fence shared memory visibility across WG.
        meta_.uses_subgroups = true;
        meta_.uses_simdgroup_matrix = true;
        struct _nir_barrier_indices bidx{};
        bidx.execution_scope = SCOPE_SUBGROUP;
        bidx.memory_scope = SCOPE_WORKGROUP;
        bidx.memory_semantics = static_cast<nir_memory_semantics>(NIR_MEMORY_ACQ_REL);
        bidx.memory_modes = nir_var_mem_shared;
        _nir_build_barrier(&b_, bidx);
        return true;
    }
    if (starts_with(op, "air.simdgroup_async_copy_2d.") && args.size() >= 12 &&
        args[2].is_ptr && args[6].is_ptr && a0() && args[3].ssa && args[4].ssa && args[5].ssa && args[7].ssa && args[8].ssa && args[9].ssa && args[10].ssa) {
        func_uses_sgm_ = true;
        meta_.uses_subgroups = true;
        meta_.uses_simdgroup_matrix = true;
        uint64_t eb = 4u;
        (void)eval_const_u64(a0(), eb);
        const uint32_t elem_bytes = static_cast<uint32_t>(std::max<uint64_t>(1u, eb));
        uint32_t chunk_tid = 0u;
        uint32_t chunk_bytes = 1u;
        if ((elem_bytes % 4u) == 0u) {
            chunk_tid = find_int_tid(32u);
            if (chunk_tid != 0u) chunk_bytes = 4u;
        }
        if (chunk_tid == 0u && (elem_bytes % 2u) == 0u) {
            chunk_tid = find_int_tid(16u);
            if (chunk_tid != 0u) chunk_bytes = 2u;
        }
        if (chunk_tid == 0u) {
            chunk_tid = find_int_tid(8u);
            chunk_bytes = 1u;
        }
        if (chunk_tid == 0u) {
            return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC, op + ": missing scalar integer type for async copy");
        }
        const uint32_t nchunks = elem_bytes / chunk_bytes;
        const uint32_t copy_bits = chunk_bytes * 8u;

        nir_def *sg_lane = nir_iand_imm(&b_, nir_load_subgroup_invocation(&b_), 31);
        nir_def *dst_row_s = as_u32(args[3].ssa);
        nir_def *dst_elm_s = as_u32(args[4].ssa);
        nir_def *dst_w = as_u32(nir_channel(&b_, args[5].ssa, 0));
        nir_def *dst_h = as_u32(nir_channel(&b_, args[5].ssa, 1));
        nir_def *src_row_s = as_u32(args[7].ssa);
        nir_def *src_elm_s = as_u32(args[8].ssa);
        nir_def *src_w = as_u32(nir_channel(&b_, args[9].ssa, 0));
        nir_def *src_h = as_u32(nir_channel(&b_, args[9].ssa, 1));
        nir_def *orig_x = as_u32(nir_channel(&b_, args[10].ssa, 0));
        nir_def *orig_y = as_u32(nir_channel(&b_, args[10].ssa, 1));
        nir_def *total_elems = nir_imul(&b_, dst_w, dst_h);

        nir_variable *idx_var = create_temp_var(glsl_uint_type(), "sg_ac_idx");
        nir_store_var(&b_, idx_var, sg_lane, 1u);
        std::vector<nir_variable *> tmp_vars(nchunks, nullptr);
        for (uint32_t c = 0; c < nchunks; ++c) {
            tmp_vars[c] = create_temp_var(glsl_type_for(chunk_tid), "sg_ac_tmp");
        }

        nir_loop *loop = nir_push_loop(&b_);
        nir_def *idx = nir_load_var(&b_, idx_var);
        nir_if *brk = nir_push_if(&b_, nir_uge(&b_, idx, total_elems));
        nir_jump(&b_, nir_jump_break);
        nir_pop_if(&b_, brk);

        nir_def *y = nir_udiv(&b_, idx, dst_w);
        nir_def *x = nir_umod(&b_, idx, dst_w);
        nir_def *sx = nir_iadd(&b_, orig_x, x);
        nir_def *sy = nir_iadd(&b_, orig_y, y);
        nir_def *in_bounds = nir_iand(&b_, nir_ult(&b_, sx, src_w), nir_ult(&b_, sy, src_h));

        nir_def *src_eidx = nir_iadd(&b_, nir_imul(&b_, sy, src_row_s), nir_imul(&b_, sx, src_elm_s));
        nir_def *dst_eidx = nir_iadd(&b_, nir_imul(&b_, y, dst_row_s), nir_imul(&b_, x, dst_elm_s));
        nir_def *src_boff = nir_imul_imm(&b_, nir_u2u64(&b_, src_eidx), static_cast<int64_t>(elem_bytes));
        nir_def *dst_boff = nir_imul_imm(&b_, nir_u2u64(&b_, dst_eidx), static_cast<int64_t>(elem_bytes));

        for (uint32_t c = 0; c < nchunks; ++c) {
            nir_store_var(&b_, tmp_vars[c], nir_imm_intN_t(&b_, 0, copy_bits), 1u);
        }
        nir_if *ib = nir_push_if(&b_, in_bounds);
        for (uint32_t c = 0; c < nchunks; ++c) {
            nir_def *off = c ? nir_iadd_imm(&b_, src_boff, static_cast<int64_t>(c * chunk_bytes)) : src_boff;
            AirVal lv;
            if (!lower_load(offset_ptr_bytes(args[6].ptr, off), chunk_tid, chunk_bytes, lv)) return false;
            nir_store_var(&b_, tmp_vars[c], lv.ssa, 1u);
        }
        nir_pop_if(&b_, ib);

        for (uint32_t c = 0; c < nchunks; ++c) {
            nir_def *off = c ? nir_iadd_imm(&b_, dst_boff, static_cast<int64_t>(c * chunk_bytes)) : dst_boff;
            AirVal sv;
            sv.type_id = chunk_tid;
            sv.ssa = nir_load_var(&b_, tmp_vars[c]);
            if (!lower_store(offset_ptr_bytes(args[2].ptr, off), sv, chunk_bytes)) return false;
        }

        nir_store_var(&b_, idx_var, nir_iadd_imm(&b_, idx, 32), 1u);
        nir_pop_loop(&b_, loop);

        out.ssa = nir_imm_int64(&b_, 1);
        return true;
    }
    if (starts_with(op, "air.simdgroup_matrix_8x8_init_filled.") && a0()) {
        func_uses_sgm_ = true;
        meta_.uses_subgroups = true;
        meta_.uses_simdgroup_matrix = true;
        out.ssa = nir_vec2(&b_, a0(), a0());
        return true;
    }
    if (starts_with(op, "air.simdgroup_matrix_8x8_init_diag.") && a0()) {
        func_uses_sgm_ = true;
        meta_.uses_subgroups = true;
        meta_.uses_simdgroup_matrix = true;
        nir_def *sg_lane = nullptr, *r = nullptr, *c0 = nullptr, *c1 = nullptr;
        sgm_coords(sg_lane, r, c0, c1);
        nir_def *v = a0();
        nir_def *zero = nir_imm_intN_t(&b_, 0, v->bit_size);
        nir_def *x = nir_bcsel(&b_, nir_ieq(&b_, r, c0), v, zero);
        nir_def *y = nir_bcsel(&b_, nir_ieq(&b_, r, c1), v, zero);
        out.ssa = nir_vec2(&b_, x, y);
        return true;
    }
    if (starts_with(op, "air.simdgroup_matrix_8x8_load.") && args.size() >= 4 &&
        args[0].is_ptr && a2() && args[3].ssa) {
        func_uses_sgm_ = true;
        meta_.uses_subgroups = true;
        meta_.uses_simdgroup_matrix = true;
        const uint32_t elem_tid = cur_mod_->types[inst.type_id].elem_type;
        const uint32_t elem_bytes = (is_bf16_type(elem_tid) || cur_mod_->types[elem_tid].kind == TypeKind::Half) ? 2u : 4u;
        nir_def *sg_lane = nullptr, *r = nullptr, *c0 = nullptr, *c1 = nullptr;
        sgm_coords(sg_lane, r, c0, c1);
        nir_def *col_s = nir_channel(&b_, a2(), 0);
        nir_def *row_s = nir_channel(&b_, a2(), 1);
        nir_def *orig_c = nir_channel(&b_, args[3].ssa, 0);
        nir_def *orig_r = nir_channel(&b_, args[3].ssa, 1);
        nir_def *gr = nir_iadd(&b_, orig_r, nir_u2u64(&b_, r));
        nir_def *gc0 = nir_iadd(&b_, orig_c, nir_u2u64(&b_, c0));
        nir_def *gc1 = nir_iadd(&b_, orig_c, nir_u2u64(&b_, c1));
        nir_def *r_term = nir_imul(&b_, gr, row_s);
        nir_def *d0 = nir_imul_imm(&b_, nir_iadd(&b_, nir_imul(&b_, gc0, col_s), r_term), static_cast<int64_t>(elem_bytes));
        nir_def *d1 = nir_imul_imm(&b_, nir_iadd(&b_, nir_imul(&b_, gc1, col_s), r_term), static_cast<int64_t>(elem_bytes));
        AirVal e0, e1;
        if (!lower_load(offset_ptr_bytes(args[0].ptr, d0), elem_tid, elem_bytes, e0) ||
            !lower_load(offset_ptr_bytes(args[0].ptr, d1), elem_tid, elem_bytes, e1)) {
            return false;
        }
        out.ssa = nir_vec2(&b_, e0.ssa, e1.ssa);
        return true;
    }
    if (starts_with(op, "air.simdgroup_matrix_8x8_store.") && args.size() >= 5 &&
        a0() && args[1].is_ptr && args[3].ssa && args[4].ssa) {
        func_uses_sgm_ = true;
        meta_.uses_subgroups = true;
        meta_.uses_simdgroup_matrix = true;
        const uint32_t elem_tid = cur_mod_->types[args[0].type_id].elem_type;
        const uint32_t elem_bytes = (is_bf16_type(elem_tid) || cur_mod_->types[elem_tid].kind == TypeKind::Half) ? 2u : 4u;
        nir_def *sg_lane = nullptr, *r = nullptr, *c0 = nullptr, *c1 = nullptr;
        sgm_coords(sg_lane, r, c0, c1);
        nir_def *col_s = nir_channel(&b_, args[3].ssa, 0);
        nir_def *row_s = nir_channel(&b_, args[3].ssa, 1);
        nir_def *orig_c = nir_channel(&b_, args[4].ssa, 0);
        nir_def *orig_r = nir_channel(&b_, args[4].ssa, 1);
        nir_def *gr = nir_iadd(&b_, orig_r, nir_u2u64(&b_, r));
        nir_def *gc0 = nir_iadd(&b_, orig_c, nir_u2u64(&b_, c0));
        nir_def *gc1 = nir_iadd(&b_, orig_c, nir_u2u64(&b_, c1));
        nir_def *r_term = nir_imul(&b_, gr, row_s);
        nir_def *d0 = nir_imul_imm(&b_, nir_iadd(&b_, nir_imul(&b_, gc0, col_s), r_term), static_cast<int64_t>(elem_bytes));
        nir_def *d1 = nir_imul_imm(&b_, nir_iadd(&b_, nir_imul(&b_, gc1, col_s), r_term), static_cast<int64_t>(elem_bytes));
        AirVal v0, v1;
        v0.type_id = elem_tid; v0.ssa = nir_channel(&b_, a0(), 0);
        v1.type_id = elem_tid; v1.ssa = nir_channel(&b_, a0(), 1);
        return lower_store(offset_ptr_bytes(args[1].ptr, d0), v0, elem_bytes) &&
               lower_store(offset_ptr_bytes(args[1].ptr, d1), v1, elem_bytes);
    }
    if (starts_with(op, "air.simdgroup_matrix_8x8_multiply_accumulate.") && args.size() >= 3 &&
        a0() && a1() && a2()) {
        func_uses_sgm_ = true;
        meta_.uses_subgroups = true;
        meta_.uses_simdgroup_matrix = true;
        nir_def *sg_lane = nullptr, *r = nullptr, *c0 = nullptr, *c1 = nullptr;
        sgm_coords(sg_lane, r, c0, c1);
        nir_def *b0 = nir_i2b(&b_, nir_iand_imm(&b_, sg_lane, 1));
        nir_def *b1 = nir_i2b(&b_, nir_iand_imm(&b_, sg_lane, 2));
        nir_def *b2 = nir_i2b(&b_, nir_iand_imm(&b_, sg_lane, 4));
        nir_def *b3 = nir_i2b(&b_, nir_iand_imm(&b_, sg_lane, 8));
        nir_def *b4 = nir_i2b(&b_, nir_iand_imm(&b_, sg_lane, 16));

        auto shfl_x = [&](nir_def *v, uint32_t mask) -> nir_def * {
            return _nir_build_shuffle_xor(&b_, v, nir_imm_int(&b_, static_cast<int>(mask)));
        };

        const bool a_bf16 = bf16_lowering_enabled() && is_bf16_type(args[0].type_id);
        const bool b_bf16 = bf16_lowering_enabled() && is_bf16_type(args[1].type_id);
        const bool c_bf16 = bf16_lowering_enabled() && is_bf16_type(args[2].type_id);
        const bool d_bf16 = bf16_lowering_enabled() && is_bf16_type(inst.type_id);
        const bool d_is_f32 = (cur_mod_->types[cur_mod_->types[inst.type_id].elem_type].kind == TypeKind::Float);
        const bool acc_f32 = d_is_f32 || d_bf16 || c_bf16 || a_bf16 || b_bf16 ||
                             (a0()->bit_size == 32) || (a1()->bit_size == 32) || (a2()->bit_size == 32) ||
                             !opts_.allow_fp16;

        // Gather A[my_r, 0..7] using 3 constant-mask shuffle_xor ops per 32b slot.
        nir_def *a_vals[8]{};
        if (a0()->bit_size == 16) {
            nir_def *ap = nir_pack_32_2x16(&b_, a0());
            nir_def *ap_x8 = shfl_x(ap, 8u);
            nir_def *alo = nir_bcsel(&b_, b3, ap_x8, ap);
            nir_def *ahi = nir_bcsel(&b_, b3, ap, ap_x8);
            nir_def *alo_x1 = shfl_x(alo, 1u);
            nir_def *ahi_x1 = shfl_x(ahi, 1u);
            nir_def *pairs[4] = {
                nir_bcsel(&b_, b0, alo_x1, alo),
                nir_bcsel(&b_, b0, alo, alo_x1),
                nir_bcsel(&b_, b0, ahi_x1, ahi),
                nir_bcsel(&b_, b0, ahi, ahi_x1),
            };
            for (int q = 0; q < 4; ++q) {
                a_vals[2 * q + 0] = nir_unpack_32_2x16_split_x(&b_, pairs[q]);
                a_vals[2 * q + 1] = nir_unpack_32_2x16_split_y(&b_, pairs[q]);
            }
        } else {
            for (int comp = 0; comp < 2; ++comp) {
                nir_def *ac = nir_channel(&b_, a0(), comp);
                nir_def *ac_x8 = shfl_x(ac, 8u);
                nir_def *alo = nir_bcsel(&b_, b3, ac_x8, ac);
                nir_def *ahi = nir_bcsel(&b_, b3, ac, ac_x8);
                nir_def *alo_x1 = shfl_x(alo, 1u);
                nir_def *ahi_x1 = shfl_x(ahi, 1u);
                a_vals[0 + comp] = nir_bcsel(&b_, b0, alo_x1, alo);
                a_vals[2 + comp] = nir_bcsel(&b_, b0, alo, alo_x1);
                a_vals[4 + comp] = nir_bcsel(&b_, b0, ahi_x1, ahi);
                a_vals[6 + comp] = nir_bcsel(&b_, b0, ahi, ahi_x1);
            }
        }

        // Gather B[0..7, my_c0..c1] using 7 constant-mask shuffle_xor ops per 32b slot.
        nir_def *b_x[8]{}, *b_y[8]{};
        if (a1()->bit_size == 16) {
            nir_def *bp = nir_pack_32_2x16(&b_, a1());
            nir_def *bp_x2 = shfl_x(bp, 2u);
            nir_def *bx0 = nir_bcsel(&b_, b1, bp_x2, bp);
            nir_def *bx1 = nir_bcsel(&b_, b1, bp, bp_x2);
            nir_def *bx0_x4 = shfl_x(bx0, 4u);
            nir_def *bx1_x4 = shfl_x(bx1, 4u);
            nir_def *lo4[4] = {
                nir_bcsel(&b_, b2, bx0_x4, bx0),
                nir_bcsel(&b_, b2, bx1_x4, bx1),
                nir_bcsel(&b_, b2, bx0, bx0_x4),
                nir_bcsel(&b_, b2, bx1, bx1_x4),
            };
            for (int k = 0; k < 4; ++k) {
                nir_def *px = shfl_x(lo4[k], 16u);
                nir_def *row_lo = nir_bcsel(&b_, b4, px, lo4[k]);
                nir_def *row_hi = nir_bcsel(&b_, b4, lo4[k], px);
                b_x[0 + k] = nir_unpack_32_2x16_split_x(&b_, row_lo);
                b_y[0 + k] = nir_unpack_32_2x16_split_y(&b_, row_lo);
                b_x[4 + k] = nir_unpack_32_2x16_split_x(&b_, row_hi);
                b_y[4 + k] = nir_unpack_32_2x16_split_y(&b_, row_hi);
            }
        } else {
            for (int comp = 0; comp < 2; ++comp) {
                nir_def *bc = nir_channel(&b_, a1(), comp);
                nir_def *bc_x2 = shfl_x(bc, 2u);
                nir_def *bx0 = nir_bcsel(&b_, b1, bc_x2, bc);
                nir_def *bx1 = nir_bcsel(&b_, b1, bc, bc_x2);
                nir_def *bx0_x4 = shfl_x(bx0, 4u);
                nir_def *bx1_x4 = shfl_x(bx1, 4u);
                nir_def *lo4[4] = {
                    nir_bcsel(&b_, b2, bx0_x4, bx0),
                    nir_bcsel(&b_, b2, bx1_x4, bx1),
                    nir_bcsel(&b_, b2, bx0, bx0_x4),
                    nir_bcsel(&b_, b2, bx1, bx1_x4),
                };
                nir_def **dst = (comp == 0) ? b_x : b_y;
                for (int k = 0; k < 4; ++k) {
                    nir_def *px = shfl_x(lo4[k], 16u);
                    dst[0 + k] = nir_bcsel(&b_, b4, px, lo4[k]);
                    dst[4 + k] = nir_bcsel(&b_, b4, lo4[k], px);
                }
            }
        }

        auto to_acc = [&](nir_def *v, bool is_bf16) -> nir_def * {
            if (is_bf16) return bf16_to_f32(v);
            if (acc_f32 && v->bit_size == 16) return nir_f2f32(&b_, v);
            if (!acc_f32 && v->bit_size == 32) return nir_f2f16(&b_, v);
            return v;
        };
        nir_def *acc_x = to_acc(nir_channel(&b_, a2(), 0), c_bf16);
        nir_def *acc_y = to_acc(nir_channel(&b_, a2(), 1), c_bf16);
        for (int m = 0; m < 8; ++m) {
            nir_def *am = to_acc(a_vals[m], a_bf16);
            nir_def *bx = to_acc(b_x[m], b_bf16);
            nir_def *by = to_acc(b_y[m], b_bf16);
            acc_x = nir_fmad(&b_, am, bx, acc_x);
            acc_y = nir_fmad(&b_, am, by, acc_y);
        }
        if (d_bf16) {
            acc_x = f32_to_bf16(acc_x);
            acc_y = f32_to_bf16(acc_y);
        } else if (!d_is_f32 && opts_.allow_fp16 && acc_x->bit_size == 32) {
            acc_x = nir_f2f16(&b_, acc_x);
            acc_y = nir_f2f16(&b_, acc_y);
        }
        out.ssa = nir_vec2(&b_, acc_x, acc_y);
        return true;
    }

    // Contract 7 strict honesty: never silently drop an unsupported intrinsic!
    std::string extra = " (argc=" + std::to_string(args.size());
    if (!args.empty()) {
        extra += ", a0=";
        if (args[0].ssa) {
            extra += "ssa";
        } else if (args[0].is_ptr) {
            extra += std::string("ptr(") + ptr_kind_name(args[0].ptr.kind) + ")";
        } else if (args[0].is_agg) {
            extra += "agg";
        } else {
            extra += "empty";
        }
    }
    extra += ")";
    return fail(A830_AIR_ERR_UNSUPPORTED_INTRINSIC, "unsupported AIR/LLVM intrinsic: " + name + extra);
}

#endif // A830_AIR_HAS_MESA

} // namespace a830::air
