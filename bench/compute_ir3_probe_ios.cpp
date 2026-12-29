// SPDX-License-Identifier: MIT
//
// compute_ir3_probe_ios.cpp -- Real K90 Silicon End-to-End M2 Compute Probe!
//
// Proves the complete A830Direct M2 compute stack live on REDMI K90 silicon
// (Qualcomm SM8750 / Adreno 830v2 0x44050001 / HackiOS iOS 26):
//   1. Compiles a real NIR compute kernel ON-DEVICE using pure static Mesa
//      `libnir.a` + `libfreedreno_ir3.a` (ZERO Gallium, ZERO Vulkan, ZERO libLLVM).
//   2. Uploads the compiled Adreno 830v2 Gen8 ISA into an A830DirectService BO.
//   3. Encodes real A8XX compute PM4 (SP_CS_*, CP_LOAD_STATE6_FRAG, CP_EXEC_CS,
//      CP_EVENT_WRITE7 CACHE_CLEAN/INVALIDATE7) directly into pinned IB1 memory.
//   4. Submits via A830DirectService zero-syscall SPSC ring (`a830_ring_push`)
//      and polls zero-syscall RO `s->timestamps->eop_ts`.
//   5. Verifies ALL 4,096 output uint32 elements bit-for-bit on CPU!
#include "a830_ring_abi.h"
#include "a830_gen8_regs.hpp"
#include "a830_ir3_mesa_bridge.h"
#include "a830_iokit_loader.hpp"

#ifdef __APPLE__
#include <mach/mach_time.h>
#else
struct mach_timebase_info_data_t { uint32_t numer; uint32_t denom; };
static inline uint64_t mach_absolute_time() { return 0; }
static inline void mach_timebase_info(mach_timebase_info_data_t *tb) { tb->numer = 1; tb->denom = 1; }
#endif

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using a830::iokit::io_service_t;
using a830::iokit::io_connect_t;

static uint64_t ticksToNs(uint64_t ticks) {
    static mach_timebase_info_data_t tb = {0, 0};
    if (tb.denom == 0) mach_timebase_info(&tb);
    return (ticks * tb.numer) / tb.denom;
}

static bool allocBo(io_connect_t conn, uint32_t ctxHandle, uint64_t bytes, uint32_t flags,
                    A830BoAllocReply &rep, uint8_t **cpuOut) {
    auto &io = a830::iokit::api();
    A830BoAllocReq req{};
    req.ctx_handle = ctxHandle;
    req.flags      = flags;
    req.bytes      = (bytes + 4095ULL) & ~4095ULL;
    req.alignment  = 4096ULL;
    size_t rsz = sizeof(rep);
    kern_return_t kr = io.callStruct(conn, A830_METHOD_BO_ALLOC, &req, sizeof(req), &rep, &rsz);
    if (kr != KERN_SUCCESS || rep.bo_handle == 0ULL || rep.gpu_iova == 0ULL) {
        fprintf(stderr, "BO_ALLOC failed kr=0x%x handle=%llu iova=0x%llx\n",
                kr, (unsigned long long)rep.bo_handle, (unsigned long long)rep.gpu_iova);
        return false;
    }
    if (cpuOut) {
        mach_vm_address_t va = 0;
        mach_vm_size_t sz = 0;
        kr = io.mapMem64(conn, rep.cpu_map_token, mach_task_self(), &va, &sz, 1 /*kIOMapAnywhere*/);
        if (kr != KERN_SUCCESS || va == 0) {
            fprintf(stderr, "BO map failed token=%u kr=0x%x\n", rep.cpu_map_token, kr);
            return false;
        }
        *cpuOut = reinterpret_cast<uint8_t *>(va);
    }
    return true;
}

int main(int argc, char **argv) {
    uint32_t count = 4096u;
    uint32_t localX = 64u;
    bool showDisasm = false;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--count") == 0 && i + 1 < argc) count = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0));
        else if (strcmp(argv[i], "--local") == 0 && i + 1 < argc) localX = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0));
        else if (strcmp(argv[i], "--disasm") == 0) showDisasm = true;
    }
    if (count == 0u) count = 4096u;
    if (localX == 0u || localX > 256u) localX = 64u;

    // 1. Compile real NIR compute kernel on-device with pure static Mesa ir3!
    printf("[a830-compute-probe] 1. Compiling real NIR kernel with static Mesa ir3 (0x44050001)...\n");
    A830Ir3CompilerConfig cfg = a830_ir3_default_config();
    A830MesaIr3Context *ir3Ctx = a830_mesa_ir3_create(&cfg);
    if (!ir3Ctx) {
        fprintf(stderr, "FAIL: a830_mesa_ir3_create failed\n");
        return 1;
    }
    printf("  GPU=%s gen=%u\n", a830_mesa_ir3_gpu_name(ir3Ctx), a830_mesa_ir3_gpu_gen(ir3Ctx));

    A830MesaIr3Program prog{};
    const uint64_t tComp0 = mach_absolute_time();
    const int32_t rc = a830_mesa_ir3_compile_smoke_compute(ir3Ctx, localX, showDisasm, &prog);
    const uint64_t tComp1 = mach_absolute_time();
    if (rc != A830_IR3_OK) {
        fprintf(stderr, "FAIL: ir3 compile rc=%d\n", rc);
        a830_mesa_ir3_destroy(ir3Ctx);
        return 2;
    }
    printf("  compiled in %.2f ms: isa=%uB instrlen=%u constlen=%u max_reg=%u max_half=%u branchstack=%u local_id=0x%02x wg_id=0x%02x\n",
           static_cast<double>(ticksToNs(tComp1 - tComp0)) / 1e6,
           prog.base.isa_bytes, prog.base.instrlen_blocks, prog.base.constlen_vec4s,
           prog.base.max_full_reg, prog.base.max_half_reg, prog.branchstack,
           prog.local_id_regid, prog.wg_id_regid);
    if (showDisasm && prog.disasm_text) {
        printf("--- ir3 disasm ---\n%s\n", prog.disasm_text);
    }

    // 2. Open A830DirectService + create zero-syscall SPSC ring
    printf("[a830-compute-probe] 2. Opening A830DirectService SPSC queue...\n");
    auto &io = a830::iokit::api();
    if (!io.loaded()) {
        fprintf(stderr, "FAIL: could not dlopen IOKit.framework\n");
        return 3;
    }
    io_service_t svc = io.getService(0, io.matching("A830DirectService"));
    if (!svc) {
        fprintf(stderr, "FAIL: A830DirectService not found (boot with a830_direct=1)\n");
        return 3;
    }
    io_connect_t conn = 0;
    kern_return_t kr = io.open(svc, mach_task_self(), 0, &conn);
    io.release(svc);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "FAIL: IOServiceOpen kr=0x%x\n", kr);
        return 4;
    }

    A830CreateContextReq creq{};
    creq.flags      = A830_CTX_PRIO_NORMAL;
    creq.ring_slots = A830_SUBMIT_RING_SLOTS;
    A830CreateContextReply crep{};
    size_t crsz = sizeof(crep);
    kr = io.callStruct(conn, A830_METHOD_CREATE_CONTEXT, &creq, sizeof(creq), &crep, &crsz);
    if (kr != KERN_SUCCESS || crep.ctx_handle == 0u) {
        fprintf(stderr, "FAIL: CREATE_CONTEXT kr=0x%x\n", kr);
        return 5;
    }
    printf("  ctx_handle=%u hw_ctx=%u asid=%u\n", crep.ctx_handle, crep.hw_ctx_id, crep.asid);

    mach_vm_address_t ringVa = 0, tsVa = 0, statVa = 0;
    mach_vm_size_t    ringSz = 0, tsSz = 0, statSz = 0;
    if (io.mapMem64(conn, crep.submit_ring_token, mach_task_self(), &ringVa, &ringSz, 1) != KERN_SUCCESS ||
        io.mapMem64(conn, crep.hw_ts_token, mach_task_self(), &tsVa, &tsSz, 1) != KERN_SUCCESS ||
        io.mapMem64(conn, crep.stat_page_token, mach_task_self(), &statVa, &statSz, 1) != KERN_SUCCESS) {
        fprintf(stderr, "FAIL: map shared pages failed\n");
        return 6;
    }

    auto *ring = reinterpret_cast<A830SubmitRing *>(ringVa);
    auto *hwTs = reinterpret_cast<const A830HwTimestamps *>(tsVa);
    auto *stat = reinterpret_cast<const A830StatPage *>(statVa);

    // 3. Allocate BOs: shader ISA (16 KiB), src/dst data, IB1 command buffer
    const uint64_t dataBytes = ((static_cast<uint64_t>(count) * 4ULL) + 4095ULL) & ~4095ULL;
    A830BoAllocReply shaderBo{}, srcBo{}, dstBo{}, ibBo{};
    uint8_t *shaderCpu = nullptr, *srcCpu = nullptr, *dstCpu = nullptr, *ibCpu = nullptr;

    if (!allocBo(conn, crep.ctx_handle, 16384u, A830_BO_CPU_MAP, shaderBo, &shaderCpu) ||
        !allocBo(conn, crep.ctx_handle, dataBytes, A830_BO_CPU_MAP, srcBo, &srcCpu) ||
        !allocBo(conn, crep.ctx_handle, dataBytes, A830_BO_CPU_MAP, dstBo, &dstCpu) ||
        !allocBo(conn, crep.ctx_handle, 16384u, A830_BO_CPU_MAP | A830_BO_IB1, ibBo, &ibCpu)) {
        return 7;
    }

    // Upload compiled Adreno 830v2 Gen8 ISA bytes (page-aligned -> 128-byte aligned!)
    memcpy(shaderCpu, prog.base.isa_code, prog.base.isa_bytes);

    auto *srcU32 = reinterpret_cast<uint32_t *>(srcCpu);
    auto *dstU32 = reinterpret_cast<uint32_t *>(dstCpu);
    for (uint32_t i = 0; i < count; ++i) {
        srcU32[i] = 0x100u + (i * 17u);
        dstU32[i] = 0xDEADCAFEu;
    }

    // 4. Encode real A8XX compute PM4 into IB1
    a830::pm4::Pm4Writer w(reinterpret_cast<uint32_t *>(ibCpu), 4096u);
    a830::gen8::emitA830ComputeContextInit(w);

    a830::gen8::ComputePipelineHwDesc pdesc{};
    pdesc.shaderIova         = shaderBo.gpu_iova;
    pdesc.instrlenBlocks     = prog.base.instrlen_blocks;
    pdesc.constlenVec4s      = prog.base.constlen_vec4s;
    pdesc.maxFullReg         = prog.base.max_full_reg;
    pdesc.maxHalfReg         = prog.base.max_half_reg;
    pdesc.branchstack        = prog.branchstack;
    pdesc.sharedBytes        = prog.shared_size;
    pdesc.localIdRegId       = prog.local_id_regid;
    pdesc.wgIdRegId          = prog.wg_id_regid;
    pdesc.linearLocalIdRegId = prog.linear_local_id_regid;
    pdesc.earlyPreamble      = (prog.early_preamble != 0u);
    pdesc.mergedRegs         = (prog.mergedregs != 0u);

    if (!a830::gen8::emitA830ComputePipeline(w, pdesc)) {
        fprintf(stderr, "FAIL: emitA830ComputePipeline failed\n");
        return 8;
    }

    const uint32_t pushConsts[8] = {
        static_cast<uint32_t>(srcBo.gpu_iova & 0xFFFFFFFFULL),
        static_cast<uint32_t>(srcBo.gpu_iova >> 32),
        static_cast<uint32_t>(dstBo.gpu_iova & 0xFFFFFFFFULL),
        static_cast<uint32_t>(dstBo.gpu_iova >> 32),
        count,
        0u, 0u, 0u,
    };
    if (!a830::gen8::emitA830ComputePushConstants(w, 0u, pushConsts, 8u)) {
        fprintf(stderr, "FAIL: emitA830ComputePushConstants failed\n");
        return 9;
    }

    const uint32_t groupsX = (count + localX - 1u) / localX;
    if (!a830::gen8::emitA830ComputeDispatch(w, groupsX, 1u, 1u, localX, 1u, 1u)) {
        fprintf(stderr, "FAIL: emitA830ComputeDispatch failed\n");
        return 10;
    }
    a830::gen8::emitA830ComputeFlush(w);

    const uint32_t ibDwords = w.dwordsWritten();
    printf("[a830-compute-probe] 3. Submitting IB1 (iova=0x%llx, %u dwords, grid=%u x %u = %u threads) via SPSC ring...\n",
           (unsigned long long)ibBo.gpu_iova, ibDwords, groupsX, localX, groupsX * localX);

    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    const uint32_t prevEop = __atomic_load_n(&hwTs->eop_ts, __ATOMIC_ACQUIRE);
    const uint64_t tSub = mach_absolute_time();

    A830SubmitSlot slot{};
    slot.ib1_iova     = ibBo.gpu_iova;
    slot.ib1_dwords   = ibDwords;
    slot.flags        = A830_SUBMIT_NONE;
    slot.fence_seq    = 1ULL;
    slot.submit_ts_ns = ticksToNs(tSub);

    if (!a830_ring_push(ring, &slot)) {
        fprintf(stderr, "FAIL: SPSC ring push failed\n");
        return 11;
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&stat->kmd_state, __ATOMIC_ACQUIRE) == A830_KMD_SLEEPING) {
        A830DoorbellReq dreq{};
        dreq.ctx_handle       = crep.ctx_handle;
        dreq.target_write_idx = __atomic_load_n(&ring->hdr.write_idx, __ATOMIC_RELAXED);
        io.callStruct(conn, A830_METHOD_RING_DOORBELL, &dreq, sizeof(dreq), nullptr, nullptr);
    }

    uint64_t tSop = 0, tEop = 0;
    while (true) {
        const uint32_t sop = __atomic_load_n(&hwTs->sop_ts, __ATOMIC_ACQUIRE);
        const uint32_t eop = __atomic_load_n(&hwTs->eop_ts, __ATOMIC_ACQUIRE);
        if (tSop == 0 && sop != prevEop) tSop = mach_absolute_time();
        if (eop != prevEop) {
            tEop = mach_absolute_time();
            break;
        }
        if (ticksToNs(mach_absolute_time() - tSub) > 2000000000ULL) {
            fprintf(stderr, "FAIL: GPU timeout! prevEop=%u sop=%u eop=%u kmd_state=%u done_fence=%llu\n",
                    prevEop, sop, eop,
                    __atomic_load_n(&stat->kmd_state, __ATOMIC_ACQUIRE),
                    (unsigned long long)__atomic_load_n(&stat->done_fence, __ATOMIC_ACQUIRE));
            return 12;
        }
    }

    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint32_t mismatches = 0u;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t expected = srcU32[i] * 3u + 0xA8300000u + i;
        if (dstU32[i] != expected) {
            if (mismatches < 8u) {
                fprintf(stderr, "  MISMATCH[%u]: got=0x%08x expected=0x%08x (src=0x%08x)\n",
                        i, dstU32[i], expected, srcU32[i]);
            }
            mismatches++;
        }
    }

    const double sopUs = tSop ? static_cast<double>(ticksToNs(tSop - tSub)) / 1000.0 : -1.0;
    const double eopUs = static_cast<double>(ticksToNs(tEop - tSub)) / 1000.0;
    printf("[a830-compute-probe] 4. GPU retired! sop-sub=%.2f us, eop-sub=%.2f us\n", sopUs, eopUs);
    printf("[a830-compute-probe]    dst[0]=0x%08x dst[1]=0x%08x dst[%u]=0x%08x\n",
           dstU32[0], dstU32[1], count - 1u, dstU32[count - 1u]);

    if (mismatches == 0u) {
        printf("[a830-compute-probe] PASS: %u / %u EXACT BIT-FOR-BIT MATCH ON ADRENO 830v2 SILICON!\n",
               count, count);
    } else {
        fprintf(stderr, "[a830-compute-probe] FAIL: %u / %u mismatches!\n", mismatches, count);
    }

    a830_mesa_ir3_free_program(&prog);
    a830_mesa_ir3_destroy(ir3Ctx);
    io.close(conn);
    return (mismatches == 0u) ? 0 : 13;
}
