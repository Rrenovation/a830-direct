/* SPDX-License-Identifier: MIT */
/*
 * a830_pm4_compute.c — Adreno 830 (Gen8, 0x44050001) compute dispatch emitter.
 */

#include "a830_pm4_encoder_internal.h"

a830_status_t a830_pm4_emit_compute_dispatch(a830_pm4_stream_t *stream,
                                             const a830_compute_dispatch_desc_t *disp) {
    if (!stream || !disp || !disp->cs) {
        return A830_ERR_INVALID_ARG;
    }
    const a830_ir3_shader_t *cs = disp->cs;
    if (cs->stage != A830_STAGE_COMPUTE) {
        return A830_ERR_INVALID_ARG;
    }
    if (!chip_id_supported(cs->chip_id)) {
        return A830_ERR_UNSUPPORTED;
    }
    if (disp->cs_iova == 0u ||
        (disp->cs_iova & (A830_SHADER_IOVA_ALIGN - 1u)) != 0u) {
        return A830_ERR_INVALID_ARG;
    }
    if (disp->is_indirect) {
        if (disp->indirect_iova == 0u ||
            disp->indirect_iova > UINT64_MAX - disp->indirect_offset ||
            ((disp->indirect_iova + disp->indirect_offset) & 3ULL) != 0ULL) {
            return A830_ERR_INVALID_ARG;
        }
    } else {
        if (disp->threadgroups[0] == 0u || disp->threadgroups[1] == 0u || disp->threadgroups[2] == 0u) {
            return A830_ERR_INVALID_ARG;
        }
    }
    if (disp->threads_per_tg[0] == 0u || disp->threads_per_tg[1] == 0u || disp->threads_per_tg[2] == 0u) {
        return A830_ERR_INVALID_ARG;
    }
    if (disp->threads_per_tg[0] > A830_CS_MAX_THREADS_PER_TG ||
        disp->threads_per_tg[1] > A830_CS_MAX_THREADS_PER_TG ||
        disp->threads_per_tg[2] > A830_CS_MAX_THREADS_PER_TG) {
        return A830_ERR_INVALID_ARG;
    }
    uint64_t total_tg_threads = (uint64_t)disp->threads_per_tg[0] *
                                (uint64_t)disp->threads_per_tg[1] *
                                (uint64_t)disp->threads_per_tg[2];
    if (total_tg_threads > A830_CS_MAX_THREADS_PER_TG) {
        return A830_ERR_INVALID_ARG;
    }

    uint32_t eff_tg_mem = disp->threadgroup_mem_bytes;
    if (cs->shared_mem_bytes > eff_tg_mem) {
        eff_tg_mem = cs->shared_mem_bytes;
    }
    if (eff_tg_mem > A830_CS_SHARED_MEM_MAX) {
        return A830_ERR_INVALID_ARG;
    }

    a830_status_t st;

    /* 1. Optional pre-dispatch memory barrier + 2. RM6_COMPUTE + 4. SP_CS_* registers */
    uint32_t cs_pvt_param = 0u, cs_pvt_sz = 0u, cs_pvt_stack = 0u;
    uint64_t cs_pvt_base = 0ULL;
    st = a830_pvtmem_encode(cs->pvtmem_size, cs->pvtmem_per_wave, A830_STAGE_COMPUTE,
                            0ULL, &cs_pvt_param, &cs_pvt_base, &cs_pvt_sz, &cs_pvt_stack);
    if (st != A830_OK) return st;

    /* 3. Compute texture/sampler/non-bindless UAV counts */
    uint32_t cs_ntex = 0u;
    uint32_t cs_nsamp = 0u;
    for (uint32_t i = 0; i < A830_MAX_STAGE_TEXTURES; i++) {
        if (disp->texture_mask & (1u << i)) cs_ntex = i + 1u;
    }
    for (uint32_t i = 0; i < A830_MAX_STAGE_SAMPLERS; i++) {
        if (disp->sampler_mask & (1u << i)) cs_nsamp = i + 1u;
    }

    uint32_t ubo_used_mask = 0u;
    for (uint32_t i = 0; i < cs->ubo_range_count && i < A830_MAX_UBO_RANGES; i++) {
        if (cs->ubo_ranges[i].binding < 32u) {
            ubo_used_mask |= (1u << cs->ubo_ranges[i].binding);
        }
    }
    uint32_t uav_slots[A830_MAX_STAGE_BUFFERS];
    uint32_t cs_nuav = 0u;
    if (!cs->uses_bindless && cs->num_ssbos > 0u) {
        for (uint32_t i = 0; i < A830_MAX_STAGE_BUFFERS; i++) {
            if ((disp->buffer_mask & (1u << i)) &&
                !(ubo_used_mask & (1u << i)) &&
                disp->buffers[i].iova != 0u) {
                uav_slots[cs_nuav++] = i;
            }
        }
    }

    uint32_t cs_half_fp = (cs->max_half_reg >= 0) ? (uint32_t)(cs->max_half_reg + 1) : 0u;
    uint32_t cs_full_fp = (cs->max_full_reg >= 0) ? (uint32_t)(cs->max_full_reg + 1) : 0u;
    uint32_t cs_instrlen = cs->instrlen ? cs->instrlen : ((cs->code_dwords + 31u) / 32u);
    if (cs_instrlen == 0u) cs_instrlen = 1u;

    uint32_t shared_chunks = (eff_tg_mem > 2048u) ? ((eff_tg_mem - 1u) / 1024u) : 1u;
    enum a830_a6xx_const_ram_mode cram_mode =
        (cs->constlen_vec4 > 256u) ? A830_CONSTLEN_512 :
        (cs->constlen_vec4 > 192u) ? A830_CONSTLEN_256 :
        (cs->constlen_vec4 > 128u) ? A830_CONSTLEN_192 : A830_CONSTLEN_128;

    uint32_t thrsz_cs = 1u; /* THREAD128 mandatory on A830 (!supports_double_threadsize), Mesa tu_shader.cc:2312,2495 */
    uint32_t wgid_reg = find_sysval_regid(cs, A830_IR3_SYSVAL_WORKGROUP_ID);
    uint32_t lid_reg = find_sysval_regid(cs, A830_IR3_SYSVAL_LOCAL_INVOCATION_ID);
    uint32_t lin_lid_reg = find_sysval_regid(cs, A830_IR3_SYSVAL_LOCAL_INVOCATION_INDEX);
    uint32_t tile_h = (disp->threads_per_tg[1] % 8u == 0u) ? 3u :
                      (disp->threads_per_tg[1] % 4u == 0u) ? 5u :
                      (disp->threads_per_tg[1] % 2u == 0u) ? 9u : 17u;

    pm4_block_t blk;
    st = a830_pm4_begin_block(stream, 72u, &blk);
    if (st != A830_OK) return st;
    uint32_t *p = blk.p;
    if (disp->memory_barrier_mask != 0u) {
        emit_event7_fast(&p, A830_EV_CACHE_CLEAN);
        emit_event7_fast(&p, A830_EV_CACHE_INVALIDATE7);
        emit_pkt7_0_fast(&p, A830_CP_WAIT_MEM_WRITES);
        emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);
    }
    emit_marker_fast(&p, A830_RM6_COMPUTE, false);
    emit_reg_fast(&p, A830_REG_SP_UPDATE_CNTL, A830_GEN8_SP_UPDATE_CNTL_CS_STATE);
    emit_reg_fast(&p, A830_REG_A7XX_SP_CS_CONST_CONFIG,
                  a830_gen8_sp_const_config(cs->constlen_vec4, 1u));
    emit_reg_fast(&p, A830_REG_A6XX_SP_CS_CONFIG,
                  a830_gen8_sp_xs_config(1u, cs_ntex, cs_nsamp, cs_nuav,
                                         cs->uses_bindless ? 0xFu : 0u));
    emit_reg_fast(&p, A830_REG_SP_PS_WAVE_CNTL, 0u);
    emit_reg_fast(&p, A830_REG_SP_CS_HYSTERESIS, 0u);
    emit_reg_fast(&p, A830_REG_A7XX_SP_CS_VGS_CNTL, 0u);
    emit_reg_fast(&p, A830_REG_A6XX_SP_CS_CNTL_0,
                  a830_gen8_sp_cs_cntl_0(cs_half_fp, cs_full_fp,
                                         shader_branchstack_hw(cs), thrsz_cs, 0u,
                                         cs->early_preamble ? 1u : 0u,
                                         cs->merged_regs ? 1u : 0u));
    emit_reg_fast(&p, A830_REG_A6XX_SP_CS_CNTL_1,
                  a830_gen8_sp_cs_cntl_1(shared_chunks, cram_mode, 0u));
    emit_reg_fast(&p, A830_REG_A6XX_SP_CS_INSTR_SIZE, cs_instrlen);
    emit_reg_fast(&p, A830_REG_A6XX_SP_CS_PROGRAM_COUNTER_OFFSET, 0u);
    emit_reg64_fast(&p, A830_REG_A6XX_SP_CS_BASE, disp->cs_iova);
    emit_pvtmem_regs_fast(&p,
                          A830_REG_A6XX_SP_CS_PVT_MEM_PARAM,
                          A830_REG_A6XX_SP_CS_PVT_MEM_BASE,
                          A830_REG_A6XX_SP_CS_PVT_MEM_SIZE,
                          A830_REG_A6XX_SP_CS_PVT_MEM_STACK_OFFSET,
                          cs_pvt_param, cs_pvt_base, cs_pvt_sz, cs_pvt_stack);
    emit_reg_fast(&p, A830_REG_A6XX_SP_CS_WIE_CNTL_0,
                  a830_gen8_sp_cs_wie_cntl_0(wgid_reg, 0xFCu, 0xFCu, lid_reg));
    emit_reg_fast(&p, A830_REG_A7XX_SP_CS_WIE_CNTL_1,
                  a830_gen8_sp_cs_wie_cntl_1(lin_lid_reg, thrsz_cs, 0u,
                                             A830_WORKITEMRASTORDER_TILED));
    emit_reg_fast(&p, A830_REG_A7XX_SP_CS_WGE_CNTL,
                  a830_gen8_sp_cs_wge_cntl(lin_lid_reg, thrsz_cs, 1u, 4u, tile_h));

    uint32_t ndrange[7] = {
        a830_gen8_sp_cs_ndrange_0(3u,
                                  disp->threads_per_tg[0] - 1u,
                                  disp->threads_per_tg[1] - 1u,
                                  disp->threads_per_tg[2] - 1u),
        disp->threads_per_tg[0] * disp->threadgroups[0],
        0u,
        disp->threads_per_tg[1] * disp->threadgroups[1],
        0u,
        disp->threads_per_tg[2] * disp->threadgroups[2],
        0u
    };
    emit_pkt4_fast(&p, A830_REG_A7XX_SP_CS_NDRANGE_0, ndrange, 7u);

    uint32_t kgroup[4] = {
        disp->threadgroups[0],
        disp->threadgroups[1],
        disp->threadgroups[2],
        a830_gen8_sp_cs_ndrange_7(disp->threads_per_tg[0] - 1u,
                                  disp->threads_per_tg[1] - 1u,
                                  disp->threads_per_tg[2] - 1u)
    };
    emit_pkt4_fast(&p, A830_REG_A7XX_SP_CS_KERNEL_GROUP_X, kgroup, 4u);
    blk.p = p;
    a830_pm4_end_block(stream, &blk);

    /* 5. UBOs / Immediates / CS Driver Params */
    st = a830_pm4i_emit_shader_const_ranges(stream, cs, disp->buffers, disp->buffer_mask, NULL, disp);
    if (st != A830_OK) return st;

    /* 6. Compute Textures / Samplers & Non-Bindless UAVs */
    uint32_t desc_used_bytes = 0u;
    if (cs_ntex > 0u || cs_nsamp > 0u) {
        st = a830_pm4i_emit_stage_tex_samp(stream, A830_STAGE_COMPUTE,
                                 disp->textures, disp->texture_mask,
                                 disp->samplers, disp->sampler_mask,
                                 disp->descriptor_bo_iova, disp->descriptor_bo_cpu,
                                 disp->descriptor_bo_size,
                                 NULL, NULL, &desc_used_bytes);
        if (st != A830_OK) return st;
    } else {
        st = a830_pm4_begin_block(stream, 16u, &blk);
        if (st != A830_OK) return st;
        p = blk.p;
        emit_reg64_fast(&p, A830_REG_A6XX_SP_CS_SAMPLER_BASE, 0u);
        emit_reg64_fast(&p, A830_REG_A6XX_SP_CS_TEXMEMOBJ_BASE, 0u);
        emit_reg_fast(&p, A830_REG_A6XX_SP_CS_TSIZE, 0u);
        blk.p = p;
        a830_pm4_end_block(stream, &blk);
    }

    if (cs_nuav > 0u) {
        uint32_t uav_bytes = cs_nuav * A830_TEX_DESC_DWORDS * 4u;
        if (disp->descriptor_bo_iova != 0u && disp->descriptor_bo_cpu != NULL) {
            if ((disp->descriptor_bo_iova & 0x3FULL) != 0u ||
                desc_used_bytes > disp->descriptor_bo_size ||
                uav_bytes > disp->descriptor_bo_size - desc_used_bytes) {
                return A830_ERR_CAPACITY;
            }
            uint32_t *dst_uav = (uint32_t *)((uint8_t *)disp->descriptor_bo_cpu + desc_used_bytes);
            for (uint32_t i = 0; i < cs_nuav; i++) {
                const a830_bound_buffer_t *ub = &disp->buffers[uav_slots[i]];
                pack_buffer_uav_desc_a830(ub->iova, ub->size, &dst_uav[i * A830_TEX_DESC_DWORDS]);
            }
            uint64_t uav_va = disp->descriptor_bo_iova + desc_used_bytes;
            st = a830_pm4_begin_block(stream, 8u, &blk);
            if (st != A830_OK) return st;
            p = blk.p;
            emit_reg64_fast(&p, A830_REG_A7XX_SP_CS_UAV_BASE, uav_va);
            emit_reg_fast(&p, A830_REG_A6XX_SP_CS_USIZE, cs_nuav & 0x7Fu);
            blk.p = p;
            a830_pm4_end_block(stream, &blk);
        } else {
            uint32_t uav_dw_cnt = cs_nuav * A830_TEX_DESC_DWORDS;
            uint32_t payload_dw = 3u + uav_dw_cnt;
#ifdef A830_PM4_HOST_TEST
            if (payload_dw > 0x3FFFu) {
                fprintf(stderr, "PM4 compute uav payload overflow cnt=%u\n", payload_dw);
                abort();
            }
#endif
            st = a830_pm4_begin_block(stream, 6u + payload_dw, &blk);
            if (st != A830_OK) return st;
            p = blk.p;
            emit_reg64_fast(&p, A830_REG_A7XX_SP_CS_UAV_BASE, 0u);
            emit_reg_fast(&p, A830_REG_A6XX_SP_CS_USIZE, cs_nuav & 0x7Fu);
            p[0] = pm4_type7_hdr_fast(A830_CP_LOAD_STATE6_FRAG, payload_dw);
            p[1] = a830_gen8_load_state6_0(0u, A830_ST6_UAV, A830_SS6_DIRECT,
                                           A830_SB6_CS_SHADER, cs_nuav);
            p[2] = 0u;
            p[3] = 0u;
            p += 4;
            for (uint32_t i = 0; i < cs_nuav; i++) {
                const a830_bound_buffer_t *ub = &disp->buffers[uav_slots[i]];
                pack_buffer_uav_desc_a830(ub->iova, ub->size, p);
                p += A830_TEX_DESC_DWORDS;
            }
            blk.p = p;
            a830_pm4_end_block(stream, &blk);
        }
    } else {
        st = a830_pm4_begin_block(stream, 8u, &blk);
        if (st != A830_OK) return st;
        p = blk.p;
        emit_reg64_fast(&p, A830_REG_A7XX_SP_CS_UAV_BASE, 0u);
        emit_reg_fast(&p, A830_REG_A6XX_SP_CS_USIZE, 0u);
        blk.p = p;
        a830_pm4_end_block(stream, &blk);
    }

    /* 7. Dispatch CS threadgroups + 8. Post-dispatch coherence barrier */
    st = a830_pm4_begin_block(stream, 16u, &blk);
    if (st != A830_OK) return st;
    p = blk.p;
    if (disp->is_indirect) {
        uint64_t ind_va = disp->indirect_iova + disp->indirect_offset;
        uint32_t exec_pkt[4] = {
            0u,
            (uint32_t)(ind_va & 0xFFFFFFFFu),
            (uint32_t)(ind_va >> 32),
            a830_gen8_cp_exec_cs_indirect_3(disp->threads_per_tg[0] - 1u,
                                            disp->threads_per_tg[1] - 1u,
                                            disp->threads_per_tg[2] - 1u)
        };
        emit_pkt7_fast(&p, A830_CP_EXEC_CS_INDIRECT, exec_pkt, 4u);
    } else {
        uint32_t exec_pkt[4] = {
            0u,
            disp->threadgroups[0],
            disp->threadgroups[1],
            disp->threadgroups[2]
        };
        emit_pkt7_fast(&p, A830_CP_EXEC_CS, exec_pkt, 4u);
    }
    emit_event7_fast(&p, A830_EV_CACHE_CLEAN);
    emit_event7_fast(&p, A830_EV_CACHE_INVALIDATE7);
    emit_pkt7_0_fast(&p, A830_CP_WAIT_MEM_WRITES);
    emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);
    emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_ME);
    blk.p = p;
    a830_pm4_end_block(stream, &blk);
    return A830_OK;
}
