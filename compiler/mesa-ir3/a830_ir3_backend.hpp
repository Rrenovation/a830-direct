// SPDX-License-Identifier: MIT
//
// a830_ir3_backend.hpp -- C++20 compiler driver binding:
//   `a830_air_frontend.hpp` -> `A830Ir3CompilerVtable` (static libnir/libfreedreno_ir3)
//   -> validated `BakedPsoArtifact` -> Seatbelt `PsoBakerSession`.
//
// Enforces Fail-Fast invariants on every compiled shader:
//   - Chip ID == A830v2 (0x44050001)
//   - ISA size > 0 and 64-byte aligned
//   - Spill bytes <= cfg.max_spill_bytes
//   - Triangle pipelines MUST carry `kDgenRastLines` (32768 degenerate triangle quirk)
#pragma once

#include "a830_ir3_backend.h"
#include "a830_air_frontend.hpp"
#include "a830_pso_pack_cache.hpp"

#include <cstdlib>
#include <cstring>

namespace a830::ir3 {

struct CompileTelemetry {
    bool     cacheHit          = false;
    uint32_t instrlenBlocks    = 0u;
    uint32_t constlenVec4s     = 0u;
    uint32_t spillBytes        = 0u;
    uint32_t isamPromotedMask  = 0u;
};

class A830Ir3Driver {
public:
    A830Ir3Driver(const A830Ir3CompilerVtable &vt,
                  const A830Ir3CompilerConfig &cfg = a830_ir3_default_config())
        : vt_(vt), cfg_(cfg) {}

    bool valid() const noexcept {
        return vt_.compile != nullptr && vt_.free_shader != nullptr &&
               a830_ir3_validate_config(&cfg_);
    }

    // Compile AIR bitcode through static `ir3` backend and persist directly in Seatbelt L1/L2 cache.
    int32_t compileAndBake(baker::PsoBakerSession &session,
                           const uint8_t *bitcode,
                           size_t bitcodeLen,
                           const air::PipelineBakeInput &in,
                           baker::BakedPsoArtifact &outPso,
                           CompileTelemetry *outTel = nullptr) {
        if (!valid() || !bitcode || bitcodeLen == 0u) {
            return A830_IR3_ERR_INVALID_ARG;
        }

        struct StateKey {
            uint32_t abi;
            uint32_t chipId;
            uint32_t stage;
            uint32_t tri;
            uint32_t fb;
            uint32_t constMask;
            uint32_t blend;
            uint32_t fmt;
            uint32_t isamEnable;
        } sk{
            cfg_.abi_version,
            cfg_.chip_id,
            static_cast<uint32_t>(in.stage),
            in.isTrianglePipe ? 1u : 0u,
            in.usesFbFetch ? 1u : 0u,
            in.constBufMask,
            in.blendStateHash,
            in.pixelFormat,
            cfg_.enable_isam_const_promo
        };

        const baker::Key32 key = baker::computePsoCacheKey(bitcode, bitcodeLen, &sk, sizeof(sk));
        int32_t lastErr = A830_IR3_OK;
        bool invokedBackend = false;
        CompileTelemetry tel{};

        const bool ok = session.getOrBake(key, outPso, [&](baker::BakedPsoArtifact &art) -> bool {
            invokedBackend = true;

            // Step 1: Validate LLVM bitcode framing without libLLVM
            const air::BitstreamScanSummary scan = air::scanLlvmBitcode(bitcode, bitcodeLen);
            if (!scan.valid) {
                lastErr = A830_IR3_ERR_INVALID_ARG;
                return false;
            }

            // Step 2: Invoke static Mesa ir3 backend
            A830Ir3ShaderRequest req{};
            req.stage            = static_cast<uint32_t>(in.stage);
            req.is_triangle_pipe = in.isTrianglePipe ? 1u : 0u;
            req.uses_fb_fetch    = in.usesFbFetch ? 1u : 0u;
            req.const_buf_mask   = in.constBufMask;
            req.blend_state_hash = in.blendStateHash;
            req.pixel_format     = in.pixelFormat;
            req.nir_or_air_bytes = bitcode;
            req.nir_or_air_len   = static_cast<uint32_t>(bitcodeLen);

            A830Ir3CompiledShader cs{};
            const int32_t rc = vt_.compile(vt_.ctx, &cfg_, &req, &cs);
            if (rc != A830_IR3_OK) {
                lastErr = rc;
                return false;
            }

            // Step 3: Strict Fail-Fast hardware verification before accepting into PSO cache!
            const bool erratumOk = (!in.isTrianglePipe) ||
                                   (cs.dgen_rast_mode == pm4::kDgenRastLines);
            const bool spillOk   = (cs.spill_bytes <= cfg_.max_spill_bytes);
            const bool isaOk     = (cs.isa_code != nullptr) &&
                                   (cs.isa_bytes > 0u) &&
                                   ((cs.isa_bytes & (A830_IR3_ISA_ALIGN_BYTES - 1u)) == 0u);
            const bool pm4Ok     = (cs.pm4_words != nullptr) &&
                                   (cs.pm4_dwords > 0u) &&
                                   (cs.pm4_dwords <= A830_IR3_MAX_PM4_STATE_DWORDS);
            const bool chipOk    = (cs.chip_id == A830_IR3_CHIP_ID_A830V2);

            if (!erratumOk) {
                vt_.free_shader(vt_.ctx, &cs);
                lastErr = A830_IR3_ERR_ERRATUM_VIOL;
                return false;
            }
            if (!spillOk) {
                vt_.free_shader(vt_.ctx, &cs);
                lastErr = A830_IR3_ERR_SPILL_EXCEEDED;
                return false;
            }
            if (!isaOk || !pm4Ok || !chipOk) {
                vt_.free_shader(vt_.ctx, &cs);
                lastErr = A830_IR3_ERR_COMPILE_FAILED;
                return false;
            }

            art.header.magic        = pm4::kPrebakedPsoMagic;
            art.header.chipId       = pm4::kChipIdA830v2;
            art.header.pm4Dwords    = cs.pm4_dwords;
            art.header.flags        = (in.isTrianglePipe ? pm4::kPsoFlagTrianglePipeline : 0u) |
                                      (cs.uses_fb_fetch  ? pm4::kPsoFlagUsesFbFetch    : 0u);
            art.header.dgenRastMode = cs.dgen_rast_mode;
            art.pm4Words.assign(cs.pm4_words, cs.pm4_words + cs.pm4_dwords);
            art.isaBytes.assign(cs.isa_code, cs.isa_code + cs.isa_bytes);

            tel.cacheHit         = false;
            tel.instrlenBlocks   = cs.instrlen_blocks;
            tel.constlenVec4s    = cs.constlen_vec4s;
            tel.spillBytes       = cs.spill_bytes;
            tel.isamPromotedMask = cs.isam_promoted_mask;

            vt_.free_shader(vt_.ctx, &cs);
            return pm4::validateA830PsoHeader(art.header);
        });

        if (!ok) {
            return (lastErr != A830_IR3_OK) ? lastErr : A830_IR3_ERR_COMPILE_FAILED;
        }
        if (!invokedBackend) {
            tel.cacheHit = true;
        }
        if (outTel) *outTel = tel;
        return A830_IR3_OK;
    }

private:
    A830Ir3CompilerVtable vt_{};
    A830Ir3CompilerConfig cfg_{};
};

} // namespace a830::ir3
