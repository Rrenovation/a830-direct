// SPDX-License-Identifier: MIT
// A830DirectMetalComputeEncoder direct PM4 compute encoding.
#include "A830MetalResources.h"
#include "A830MetalPipelines.h"
#include "A830MetalQueue.h"
#include "A830MetalEncoders.h"

@implementation A830DirectMetalComputeEncoder

+ (void)initialize {
    a830InitDebugConfig();
    if (self == [A830DirectMetalComputeEncoder class]) {
        attachProtocolIfPresent(self, "MTLComputeCommandEncoder");
        attachProtocolIfPresent(self, "MTLCommandEncoder");
    }
}

- (instancetype)initWithA830CommandBuffer:(A830DirectMetalCommandBuffer *)cmdBuf {
    self = [super initWithCommandBuffer:reinterpret_cast<id<MTLCommandBuffer>>(cmdBuf)];
    if (!self) return nil;
    _cmdBuf = cmdBuf;
    _st = [cmdBuf a830AcquireComputeEncoderState];
    return self;
}

- (void)dealloc {
    if (_st) {
        _st->resetForReuse();
        [a830CmdBufQueue(_cmdBuf) returnComputeEncoderState:_st];
        _st = nullptr;
    }
}

- (id<MTLDevice>)device { return [_cmdBuf device]; }

- (void)setComputePipelineState:(id<MTLComputePipelineState>)state {
    if (_ended) return;
    A830ComputeEncoderState *st = _st;
    A830DirectMetalComputePipeline *pso = reinterpret_cast<A830DirectMetalComputePipeline *>(state);
    if (pso == st->pipeline) return;
    st->pipeline = pso;
    st->pipeEmitted = NO;
    st->emittedSharedBytes = UINT32_MAX;
    a830RetainResourceFast(_cmdBuf, pso);
}

- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (_ended || index >= 32) return;
    A830ComputeEncoderState *st = _st;
    A830DirectMetalBuffer *b = reinterpret_cast<A830DirectMetalBuffer *>(buffer);
    st->bufferBaseIovas[index] = b ? [b a830Iova] : 0ULL;
    st->bufferBaseSizes[index] = b ? b->_length : 0ULL;
    st->bufferBaseCpu[index]   = b ? reinterpret_cast<const uint8_t *>([b contents]) : nullptr;
    st->bufferIovas[index] = st->bufferBaseIovas[index] ? (st->bufferBaseIovas[index] + offset) : 0ULL;
    st->bufferSizes[index] = (st->bufferBaseSizes[index] > offset) ? (st->bufferBaseSizes[index] - offset) : 0ULL;
    st->bufferCpu[index]   = (st->bufferBaseCpu[index] && st->bufferBaseSizes[index] > offset) ? (st->bufferBaseCpu[index] + offset) : nullptr;
    if (b) {
        st->boundBufMask |= (1u << index);
        a830RetainResourceFast(_cmdBuf, b);
    } else {
        st->boundBufMask &= ~(1u << index);
    }
}

- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (_ended || index >= 32) return;
    A830ComputeEncoderState *st = _st;
    if (st->bufferBaseIovas[index] == 0ULL) return;
    st->bufferIovas[index] = st->bufferBaseIovas[index] + offset;
    st->bufferSizes[index] = (st->bufferBaseSizes[index] > offset) ? (st->bufferBaseSizes[index] - offset) : 0ULL;
    st->bufferCpu[index]   = (st->bufferBaseCpu[index] && st->bufferBaseSizes[index] > offset) ? (st->bufferBaseCpu[index] + offset) : nullptr;
}

- (void)setBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
    }
}

- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (_ended || index >= 32 || !bytes || length == 0) return;
    A830ComputeEncoderState *st = _st;
    void *dst = nullptr;
    const uint64_t iova = a830AllocCmdBufScratch(_cmdBuf, static_cast<uint32_t>(length), &dst);
    if (iova && dst) std::memcpy(dst, bytes, length);
    st->bufferBaseIovas[index] = iova;
    st->bufferBaseSizes[index] = length;
    st->bufferBaseCpu[index]   = nullptr;
    st->bufferIovas[index] = iova;
    st->bufferSizes[index] = length;
    st->bufferCpu[index]   = nullptr;
    st->boundBufMask |= (1u << index);
}

- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    if (_ended || index >= 32) return;
    A830ComputeEncoderState *st = _st;
    A830DirectMetalTexture *t = reinterpret_cast<A830DirectMetalTexture *>(texture);
    st->csTextures[index] = t;
    if (t) {
        st->csTexMask |= (1u << index);
        [t a830PrepareGpuReadOnCommandBuffer:_cmdBuf];
        if ((t->_usage & MTLTextureUsageShaderWrite) != 0) {
            [t a830NoteGpuWriteOnCommandBuffer:_cmdBuf];
            st->csTexWriteMask |= (1u << index);
        } else {
            st->csTexWriteMask &= ~(1u << index);
        }
        a830RetainResourceFast(_cmdBuf, texture);
    } else {
        st->csTexMask &= ~(1u << index);
        st->csTexWriteMask &= ~(1u << index);
    }
}
- (void)setTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setTexture:textures[i] atIndex:range.location + i];
    }
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    if (_ended || index >= 16) return;
    A830ComputeEncoderState *st = _st;
    A830DirectMetalSampler *s = reinterpret_cast<A830DirectMetalSampler *>(sampler);
    st->csSamplers[index] = s;
    if (s) {
        st->csSmpMask |= (1u << index);
        a830RetainResourceFast(_cmdBuf, sampler);
    } else {
        st->csSmpMask &= ~(1u << index);
    }
}
- (void)setSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setSamplerState:samplers[i] atIndex:range.location + i];
    }
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    if (_ended || index >= 32) return;
    A830ComputeEncoderState *st = _st;
    st->tgMemLengths[index] = static_cast<uint32_t>((length + 15u) & ~15u);
    if (length > 0) st->tgMemMask |= (1u << index);
    else            st->tgMemMask &= ~(1u << index);
}
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height {
    if (_ended) return;
    A830ComputeEncoderState *st = _st;
    st->imageblockSize[0] = static_cast<uint32_t>(width);
    st->imageblockSize[1] = static_cast<uint32_t>(height);
}
- (void)useResource:(id<MTLResource>)res usage:(MTLResourceUsage)usage { (void)res; (void)usage; }
- (void)useResources:(const id<MTLResource> *)res count:(NSUInteger)cnt usage:(MTLResourceUsage)usage { (void)res; (void)cnt; (void)usage; }

- (void)memoryBarrierWithScope:(MTLBarrierScope)scope {
    (void)scope;
    if (_ended) return;
    const A830DirectIb1Ops ops = a830CmdBufDirectIb1Ops(_cmdBuf);
    a830_pm4_stream_t *s = ops.ensure(ops.ctx, 32u);
    if (!s) return;
    a830::pm4::Pm4Writer wr(s->words + s->word_count, s->word_capacity - s->word_count);
    a830::gen8::emitA830ComputeFlush(wr);
    if (!wr.overflowed()) {
        s->word_count += wr.dwordsWritten();
        ops.commit(ops.ctx);
    }
}

- (void)a830DispatchGroupsX:(uint32_t)gx Y:(uint32_t)gy Z:(uint32_t)gz
                     localX:(uint32_t)lx Y:(uint32_t)ly Z:(uint32_t)lz
                      lastX:(uint32_t)llx Y:(uint32_t)lly Z:(uint32_t)llz
               indirectIova:(uint64_t)indirectIova
                     gridX:(uint32_t)gridX
                     gridY:(uint32_t)gridY
                     gridZ:(uint32_t)gridZ {
    A830ComputeEncoderState *st = _st;
    if (_ended || !st || !st->pipeline) return;
    A830DirectMetalComputePipeline *pso = st->pipeline;
    // Validate threadgroup size against occupancy-derived limit before emitting any PM4.
    const uint64_t tgThreads = static_cast<uint64_t>(lx) * static_cast<uint64_t>(ly) * static_cast<uint64_t>(lz);
    if (tgThreads > static_cast<uint64_t>(pso->_maxTotalThreadsPerThreadgroup)) {
        a830LogDiagOnce("[A830DirectMetal] CS threadgroup exceeds maxTotalThreads fn=%s tg=%ux%ux%u (%llu) maxTg=%lu maxWaves=%u",
                        pso->_kernelName ? [pso->_kernelName UTF8String] : "?",
                        lx, ly, lz, static_cast<unsigned long long>(tgThreads),
                        static_cast<unsigned long>(pso->_maxTotalThreadsPerThreadgroup),
                        pso->_maxWaves);
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInvalidResource
                             detail:@"A830DirectMetal compute threadgroup exceeds maxTotalThreadsPerThreadgroup"];
        return;
    }
    a830CmdBufMarkGpuWrite(_cmdBuf);

    const A830DirectIb1Ops ops = a830CmdBufDirectIb1Ops(_cmdBuf);
    if (!st->ctxInited) {
        if (a830_direct_settle_sysmem_end(&ops) != A830_EMIT_OK) {
            [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                 detail:@"A830DirectMetal compute sysmem settle failed"];
            return;
        }
        if (a830CmdBufDirtyRtAny(_cmdBuf) || *ops.ccu_color_dirty != 0u ||
            *ops.ccu_depth_dirty != 0u || *ops.uche_dirty != 0u) {
            const uint8_t hasDepth = (a830CmdBufDirtyRtHasDepth(_cmdBuf) || *ops.ccu_depth_dirty != 0u) ? 1u : 0u;
            if (a830_blit_emit_dirty_rt_barrier(&ops, hasDepth, 1u) != A830_EMIT_OK) {
                [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                     detail:@"A830DirectMetal compute dirty-RT barrier failed"];
                return;
            }
            [_cmdBuf clearDirtyRts];
        }
    }

    // Reserve worst-case dwords for this dispatch on the CB's single direct IB1 stream.
    const uint32_t needDw = 256u + static_cast<uint32_t>(pso->_immWords.size()) * 2u + 64u;
    const uint64_t prevSegIova = _cmdBuf->_directIb1SegIova;
    a830_pm4_stream_t *s = ops.ensure(ops.ctx, needDw);
    if (!s) {
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                             detail:@"A830DirectMetal compute IB1 allocation failed"];
        return;
    }
    if (_cmdBuf->_directIb1SegIova != prevSegIova) {
        st->ctxInited = NO;
        st->pipeEmitted = NO;
    }
    a830::pm4::Pm4Writer wr(s->words + s->word_count, s->word_capacity - s->word_count);

    if (!st->ctxInited) {
        a830::gen8::emitA830ComputeContextInit(wr);
        st->ctxInited = YES;
    } else if (st->dispatchCount > 0u) {
        // Metal serial compute encoders guarantee implicit UCHE/cache ordering between dispatches
        // (critical for separable H->V blur kernels like D8F18H -> D8F18V).
        a830::gen8::emitA830ComputeFlush(wr);
    }

    // Compute total SLM = static shared + precomputed dynamic [[threadgroup(N)]] slots + imageblock.
    const uint32_t staticAligned = (pso->_sharedBytes + 15u) & ~15u;
    uint32_t dynShared = 0u;
    const uint32_t dynCount = static_cast<uint32_t>(pso->_dynTgIndices.size());
    uint32_t dynOffsets[32];
    for (uint32_t k = 0u; k < dynCount; ++k) {
        dynOffsets[k] = staticAligned + dynShared;
        dynShared += st->tgMemLengths[pso->_dynTgIndices[k]];
    }
    const uint64_t ibBase64 = (static_cast<uint64_t>(staticAligned) + dynShared + 15ULL) & ~15ULL;
    const uint32_t ibW = st->imageblockSize[0] ? st->imageblockSize[0] : (lx ? lx : 16u);
    const uint32_t ibH = st->imageblockSize[1] ? st->imageblockSize[1] : (ly ? ly : 16u);
    const uint32_t ibDataSz = pso->_imageblockDataSize;
    const uint64_t ibBytes64 = ibDataSz ? (((static_cast<uint64_t>(ibW) * ibH * ibDataSz) + 15ULL) & ~15ULL) : 0ULL;
    if (ibBase64 > 32768ULL || ibBase64 + ibBytes64 > 32768ULL) {
        a830LogDiagOnce("[A830DirectMetal] CS SLM exceeds 32 KiB limit: ibBase=%llu ibBytes=%llu shader=%s",
                    static_cast<unsigned long long>(ibBase64),
                    static_cast<unsigned long long>(ibBytes64),
                    pso->_kernelName ? [pso->_kernelName UTF8String] : "?");
        return;
    }
    const uint32_t ibBase = static_cast<uint32_t>(ibBase64);
    const uint32_t ibBytes = static_cast<uint32_t>(ibBytes64);
    const uint32_t effSharedBytes = ibBase + ibBytes;
    const bool needVaTable = (dynCount >= 2u || ibDataSz > 0u || pso->_usesVaTable);

    if (!st->pipeEmitted || effSharedBytes != st->emittedSharedBytes) {
        if (pso->_pm4Bo.iova != 0ULL && pso->_pm4Dwords > 0u &&
            effSharedBytes == pso->_hwDesc.sharedBytes) {
            wr.emitIndirectBuffer(pso->_pm4Bo.iova, pso->_pm4Dwords);
        } else {
            a830::gen8::ComputePipelineHwDesc hw = pso->_hwDesc;
            hw.sharedBytes = effSharedBytes;
            a830::gen8::emitA830ComputePipeline(wr, hw);
        }
        if (pso->_constsUboIdx >= 0 && pso->_constantDataSize > 0u) {
            a830::gen8::emitA830ComputeUboDesc(
                wr,
                static_cast<uint32_t>(pso->_constsUboIdx),
                pso->_shaderBo.iova + pso->_constantDataOffset,
                pso->_constantDataSize);
        }
        if (!pso->_immWords.empty()) {
            a830::gen8::emitA830ComputePushConstants(
                wr,
                pso->_immConstOffsetVec4,
                pso->_immWords.data(),
                static_cast<uint32_t>(pso->_immWords.size()));
        }
        st->pipeEmitted = YES;
        st->emittedSharedBytes = effSharedBytes;
    }

    bool indirectPreFlushed = false;
    // Upload ir3_driver_params_cs if the shader reads num_workgroups / local_group_size
    if (pso->_csNumWorkgroupsConstId != a830::gen8::kInvalidRegId) {
        const uint32_t dstVec4Off = pso->_csNumWorkgroupsConstId / 4u;
        if (indirectIova != 0ULL) {
            void *slabRaw = nullptr;
            const uint64_t slabIova = [a830CmdBufQueue(_cmdBuf) allocScratchSlab:64u
                                                            outCpuPtr:&slabRaw
                                                             zeroInit:YES
                                                           forCmdBuf:_cmdBuf];
            if (slabIova == 0ULL) {
                a830LogDiagOnce("[A830DirectMetal] CS indirect driver-param slab alloc failed iova=0x%llx", (unsigned long long)slabIova);
                return;
            }
            // slab[0..11] = { 0,0,0, 3u, 0,0,0, 64u, lx,ly,lz, 6u } (dp[0..2] filled by GPU below).
            const uint32_t initDp[12] = {
                0u, 0u, 0u, 3u,
                0u, 0u, 0u, 64u,
                lx, ly, lz, 6u,
            };
            std::memcpy(slabRaw, initDp, sizeof(initDp));
            __atomic_thread_fence(__ATOMIC_SEQ_CST);

            // Ensure prior GPU writes to indirectIova and CPU tail writes are visible to CP ME (Mesa tu_cmd_buffer.cc:9768).
            if (!wr.reserve(3u)) return;
            wr.emitRaw(a830::pm4::pkt7Header(a830::pm4::kCpEventWrite7, 1u));
            wr.emitRaw(a830::gen8::kA8EvCacheClean);
            wr.emitWaitForIdle();

            // Copy 3 dwords (threadgroupsPerGrid[0..2]) from indirectIova to slab[0..2] via CP_MEM_TO_MEM (0x73).
            if (!wr.reserve(18u)) return;
            for (uint32_t wIdx = 0u; wIdx < 3u; ++wIdx) {
                const uint64_t dstAddr = slabIova + static_cast<uint64_t>(wIdx) * 4ULL;
                const uint64_t srcAddr = indirectIova + static_cast<uint64_t>(wIdx) * 4ULL;
                wr.emitRaw(a830::pm4::pkt7Header(0x73u, 5u));
                wr.emitRaw(0u);
                wr.emitRaw(static_cast<uint32_t>(dstAddr & 0xFFFFFFFFULL));
                wr.emitRaw(static_cast<uint32_t>(dstAddr >> 32));
                wr.emitRaw(static_cast<uint32_t>(srcAddr & 0xFFFFFFFFULL));
                wr.emitRaw(static_cast<uint32_t>(srcAddr >> 32));
            }

            // Mesa 3-step sync after indirect CP_MEM_TO_MEM (tu_cmd_buffer.cc:9780-9782):
            // CP_WAIT_MEM_WRITES -> CACHE_INVALIDATE7 -> WFI (CP_MEM_TO_MEM implicitly performs CP_WAIT_FOR_ME).
            if (!wr.reserve(6u)) return;
            wr.emitRaw(a830::pm4::pkt7Header(0x12u, 0u)); // CP_WAIT_MEM_WRITES (0x12)
            wr.emitRaw(a830::pm4::pkt7Header(a830::pm4::kCpEventWrite7, 1u));
            wr.emitRaw(a830::gen8::kA8EvCacheInvalidate7);
            wr.emitWaitForIdle();

            // Load 3 vec4 (12 dwords) from 16B-aligned slabIova into CS constant registers at dstVec4Off.
            const uint32_t loadDw0 = (dstVec4Off & 0x3FFFu) |
                                     (static_cast<uint32_t>(a830::gen8::kStConstants) << 14) |
                                     (static_cast<uint32_t>(a830::gen8::kSsIndirect)  << 16) |
                                     (static_cast<uint32_t>(a830::gen8::kSbCsShader)  << 18) |
                                     (3u                                              << 22); // NUM_UNIT = 3 vec4s
            wr.emitRaw(a830::pm4::pkt7Header(a830::pm4::kCpLoadState6Frag, 3u));
            wr.emitRaw(loadDw0);
            wr.emitRaw(static_cast<uint32_t>(slabIova & 0xFFFFFFFFULL));
            wr.emitRaw(static_cast<uint32_t>(slabIova >> 32));
            indirectPreFlushed = true;
        } else {
            const uint32_t dp[12] = {
                gx, gy, gz, 3u,
                gridX, gridY, gridZ, 64u, // air_to_nir.cpp:2215 uses base_group for [[threads_per_grid]]
                lx, ly, lz, 6u,
            };
            a830::gen8::emitA830ComputePushConstants(
                wr, dstVec4Off, dp, 12u);
        }
    }

    // Pack Adreno 830 Gen8 64B bindless descriptors for all active buffer/texture/sampler bindings!
    if (pso->_usesBindless && (!pso->_bindings.empty() || !pso->_prebakedSamplers.empty() || needVaTable)) {
        const uint32_t minSlots = 32u;
        const uint32_t numSlots = ((pso->_maxDescSlot + 1u) < minSlots)
                                      ? minSlots
                                      : (((pso->_maxDescSlot + 1u) + 3u) & ~3u);
        void *slabCpu = nullptr;
        const uint64_t slabIova = a830AllocCmdBufScratch(_cmdBuf, numSlots * 64u, &slabCpu);
        if (slabIova && slabCpu) {
            auto *slots = reinterpret_cast<uint32_t *>(slabCpu);
            for (const auto &b : pso->_bindings) {
                if (b.desc_set != 0u || b.desc_slot >= numSlots) continue;
                uint32_t *dstDw = slots + b.desc_slot * 16u;
                if (b.kind == A830_AIR_BIND_BUFFER_CONSTANT && b.metal_index < 32u) {
                    uint64_t va = st->bufferIovas[b.metal_index];
                    uint64_t sz = st->bufferSizes[b.metal_index];
                    if (va) {
                        if (sz == 0ULL) sz = b.buffer_size ? b.buffer_size : 16ULL;
                        if ((va & 0xFULL) != 0ULL && st->bufferCpu[b.metal_index] != nullptr) {
                            const uint64_t wantSz = b.buffer_size
                                ? std::min<uint64_t>(sz, static_cast<uint64_t>(b.buffer_size))
                                : std::min<uint64_t>(sz, 65536ULL);
                            const uint64_t copyLen = wantSz ? wantSz : 16ULL;
                            void *stagedCpu = nullptr;
                            const uint64_t staged = a830AllocCmdBufScratch(_cmdBuf, static_cast<uint32_t>(copyLen), &stagedCpu);
                            if (staged && stagedCpu) {
                                std::memcpy(stagedCpu, st->bufferCpu[b.metal_index], static_cast<size_t>(copyLen));
                                va = staged;
                                sz = copyLen;
                            }
                        }
                        if (!a830::gen8::packA830UboDescriptor(va, sz, dstDw)) {
                            a830LogDiagOnce("[A830DirectMetal] CS FAIL-FAST: UBO pack failed fn=%s slot=%u va=0x%llx sz=%llu",
                                        pso->_kernelName ? [pso->_kernelName UTF8String] : "?",
                                        b.metal_index, (unsigned long long)va, (unsigned long long)sz);
                            return;
                        }
                    } else {
                        std::memset(dstDw, 0, sizeof(uint32_t) * 16u);
                    }
                } else if (b.kind == A830_AIR_BIND_BUFFER_DEVICE && b.metal_index < 32u) {
                    const uint64_t va = st->bufferIovas[b.metal_index];
                    uint64_t sz = st->bufferSizes[b.metal_index];
                    if (va) {
                        if (sz == 0ULL) sz = b.buffer_size ? b.buffer_size : 16ULL;
                        if (!a830::gen8::packA830SsboDescriptor(va, sz, dstDw)) {
                            a830LogDiagOnce("[A830DirectMetal] CS FAIL-FAST: SSBO pack failed fn=%s slot=%u va=0x%llx sz=%llu",
                                        pso->_kernelName ? [pso->_kernelName UTF8String] : "?",
                                        b.metal_index, (unsigned long long)va, (unsigned long long)sz);
                            return;
                        }
                    } else {
                        std::memset(dstDw, 0, sizeof(uint32_t) * 16u);
                    }
                } else if (b.kind == A830_AIR_BIND_TEXTURE && b.metal_index < 32u) {
                    A830DirectMetalTexture *t = st->csTextures[b.metal_index];
                    if (!t) {
                        std::memcpy(dstDw, a830NullTextureDesc(), sizeof(uint32_t) * 16u);
                    } else if (![t a830NeedsCpuSync] && t->_hwTexDescValid && t->_hwTexDescLayoutGen == t->_backing->_layoutGen) {
                        std::memcpy(dstDw, t->_hwTexDesc, sizeof(uint32_t) * 16u);
                    } else if (![t a830PackTextureDescriptor:dstDw]) {
                        a830LogDiagOnce("[A830DirectMetal] CS FAIL-FAST: texture desc pack failed fn=%s slot=%u %lux%lu fmt=%lu",
                                    pso->_kernelName ? [pso->_kernelName UTF8String] : "?",
                                    b.metal_index, (unsigned long)t->_width, (unsigned long)t->_height,
                                    (unsigned long)t->_pixelFormat);
                        return;
                    }
                } else if (b.kind == A830_AIR_BIND_SAMPLER && b.metal_index < 16u) {
                    A830DirectMetalSampler *smp = st->csSamplers[b.metal_index];
                    std::memcpy(dstDw, smp ? smp->_hwDesc : a830DefaultSamplerDesc(), sizeof(uint32_t) * 16u);
                } else if (b.kind == A830_AIR_BIND_TEX_MIP_TABLE) {
                    A830DirectMetalTexture *t = st->csTextures[b.metal_index];
                    const uint32_t *const nullTexDw = a830NullTextureDesc();
                    const uint32_t validMips = t ? std::min<uint32_t>(b.buffer_size, static_cast<uint32_t>(t->_mipmapLevelCount)) : 0u;
                    for (uint32_t m = 0u; m < b.buffer_size; ++m) {
                        uint32_t *mipDst = slots + (b.desc_slot + m) * 16u;
                        if (m < validMips) {
                            if (![t a830PackStorageDescriptorForMipLevel:m outDwords:mipDst]) {
                                a830LogDiagOnce("[A830DirectMetal] CS FAIL-FAST: mip-table pack failed fn=%s tex=%u mip=%u %lux%lu fmt=%lu",
                                                pso->_kernelName ? [pso->_kernelName UTF8String] : "?",
                                                b.metal_index, m,
                                                static_cast<unsigned long>(t->_width),
                                                static_cast<unsigned long>(t->_height),
                                                static_cast<unsigned long>(t->_pixelFormat));
                                [_cmdBuf markEncodingError:MTLCommandBufferErrorInvalidResource
                                                     detail:@"A830DirectMetal compute mip-table descriptor pack failed"];
                                return;
                            }
                        } else {
                            std::memcpy(mipDst, nullTexDw, sizeof(uint32_t) * 16u);
                        }
                    }
                }
            }
            if (needVaTable && numSlots > 31u) {
                uint32_t vaTbl[100]{};
                for (uint32_t i = 0u; i < 32u; ++i) {
                    vaTbl[2u * i + 0u] = static_cast<uint32_t>(st->bufferIovas[i] & 0xFFFFFFFFULL);
                    vaTbl[2u * i + 1u] = static_cast<uint32_t>(st->bufferIovas[i] >> 32);
                }
                for (uint32_t k = 0u; k < dynCount && k < 32u; ++k) {
                    vaTbl[64u + k] = dynOffsets[k];
                }
                vaTbl[96u] = ibBase;
                vaTbl[97u] = ibW;
                vaTbl[98u] = ibH;
                vaTbl[99u] = ibDataSz;
                void *tblCpu = nullptr;
                const uint64_t tblVa = a830AllocCmdBufScratch(_cmdBuf, sizeof(vaTbl), &tblCpu);
                if (tblVa && tblCpu) {
                    std::memcpy(tblCpu, vaTbl, sizeof(vaTbl));
                    a830::gen8::packA830UboDescriptor(tblVa, sizeof(vaTbl), slots + 31u * 16u);
                } else {
                    std::memset(slots + 31u * 16u, 0, 64u);
                }
            }
            for (const auto &ps : pso->_prebakedSamplers) {
                if (ps.descSlot >= numSlots) continue;
                std::memcpy(slots + ps.descSlot * 16u, ps.hwDesc, sizeof(ps.hwDesc));
            }
            __atomic_thread_fence(__ATOMIC_RELEASE);
            a830::gen8::emitA830ComputeBindlessBase(wr, 0u, slabIova);
        }
    }

    if (st->csTexWriteMask != 0u) {
        uint32_t m = st->csTexWriteMask;
        while (m) {
            const uint32_t i = static_cast<uint32_t>(__builtin_ctz(m));
            m &= (m - 1u);
            A830TextureBacking *bk = st->csTextures[i]->_backing;
            [_cmdBuf markDirtyRtIova:(a830BackingIsGpuRotated(bk) ? bk->_physBo.iova : bk->_bo.iova) isDepth:NO];
        }
    }

    if (__builtin_expect(gA830TraceFilter.active ||
                           ((a830RuntimeCtrlFlags(a830QueueStat(a830CmdBufQueue(_cmdBuf))) & A830_CTRL_LOG_COMPUTE) != 0u), 0)) {
        A830DirectMetalTexture *bt = nil;
        for (uint32_t i = 0u; i < 32u; ++i) {
            A830DirectMetalTexture *t = st->csTextures[i];
            if (t && a830DbgMatchFilter(static_cast<uint32_t>(t->_width), static_cast<uint32_t>(t->_height),
                                        t->_backing->_iosurface ? IOSurfaceGetID(t->_backing->_iosurface) : 0u)) { bt = t; break; }
        }
        if (bt || !gA830TraceFilter.active) {
            A830TextureBacking *bk = bt ? bt->_backing : nil;
            a830LogDiag("[A830-CS] pid=%d fn=%s grid=%ux%ux%u tg=%ux%ux%u tex=%ux%u fmt=%u tile=%u ubwc=%u sid=%u maxTg=%lu mw=%u fr=%d hr=%d br=%u sh=%u/%u",
                static_cast<int>(getpid()), pso->_kernelName ? [pso->_kernelName UTF8String] : "?",
                gx, gy, gz, lx, ly, lz, bt ? (unsigned)bt->_width : 0u, bt ? (unsigned)bt->_height : 0u,
                bt ? (unsigned)bt->_pixelFormat : 0u, (bk && bk->_layout.tile_mode == A830_TILE_6_3) ? 1u : 0u,
                (bk && bk->_layout.ubwc) ? 1u : 0u, (bk && bk->_iosurface) ? IOSurfaceGetID(bk->_iosurface) : 0u,
                static_cast<unsigned long>(pso->_maxTotalThreadsPerThreadgroup), pso->_maxWaves,
                static_cast<int>(static_cast<int32_t>(pso->_hwDesc.maxFullReg)),
                static_cast<int>(static_cast<int32_t>(pso->_hwDesc.maxHalfReg)),
                static_cast<unsigned>(pso->_hwDesc.branchstack),
                static_cast<unsigned>(pso->_sharedBytes), static_cast<unsigned>(effSharedBytes));
        }
    }
    if (indirectIova != 0ULL) {
        a830::gen8::emitA830ComputeDispatchIndirect(wr, indirectIova, lx, ly, lz, indirectPreFlushed);
    } else {
        a830::gen8::emitA830ComputeDispatchNonUniform(wr, gx, gy, gz, lx, ly, lz, llx, lly, llz);
    }
    if (wr.overflowed()) {
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                             detail:@"A830DirectMetal compute IB1 overflow"];
        return;
    }
    s->word_count += wr.dwordsWritten();
    *ops.in_compute_mode = 1u;
    *ops.uche_dirty = 1u;
    ops.commit(ops.ctx);
    st->dispatchCount++;
}

- (void)dispatchThreadgroups:(MTLSize)threadgroupsPerGrid
       threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    const uint32_t gx = threadgroupsPerGrid.width  ? static_cast<uint32_t>(threadgroupsPerGrid.width)  : 1u;
    const uint32_t gy = threadgroupsPerGrid.height ? static_cast<uint32_t>(threadgroupsPerGrid.height) : 1u;
    const uint32_t gz = threadgroupsPerGrid.depth  ? static_cast<uint32_t>(threadgroupsPerGrid.depth)  : 1u;
    const uint32_t lx = threadsPerThreadgroup.width  ? static_cast<uint32_t>(threadsPerThreadgroup.width)  : 1u;
    const uint32_t ly = threadsPerThreadgroup.height ? static_cast<uint32_t>(threadsPerThreadgroup.height) : 1u;
    const uint32_t lz = threadsPerThreadgroup.depth  ? static_cast<uint32_t>(threadsPerThreadgroup.depth)  : 1u;
    [self a830DispatchGroupsX:gx Y:gy Z:gz localX:lx Y:ly Z:lz lastX:lx Y:ly Z:lz indirectIova:0ULL gridX:0u gridY:0u gridZ:0u];
}

- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer
                          indirectBufferOffset:(NSUInteger)indirectBufferOffset
                         threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    if (_ended || !indirectBuffer) return;
    A830DirectMetalBuffer *ib = reinterpret_cast<A830DirectMetalBuffer *>(indirectBuffer);
    const uint64_t va = [ib a830Iova] + indirectBufferOffset;
    if (va == 0ULL || (va & 3ULL) != 0ULL) return;
    [_cmdBuf retainResourceIfNeeded:ib];
    const uint32_t lx = threadsPerThreadgroup.width  ? static_cast<uint32_t>(threadsPerThreadgroup.width)  : 1u;
    const uint32_t ly = threadsPerThreadgroup.height ? static_cast<uint32_t>(threadsPerThreadgroup.height) : 1u;
    const uint32_t lz = threadsPerThreadgroup.depth  ? static_cast<uint32_t>(threadsPerThreadgroup.depth)  : 1u;
    [self a830DispatchGroupsX:1u Y:1u Z:1u localX:lx Y:ly Z:lz lastX:lx Y:ly Z:lz indirectIova:va gridX:0u gridY:0u gridZ:0u];
}

- (void)dispatchThreads:(MTLSize)threadsPerGrid
  threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    const uint32_t tx = threadsPerGrid.width  ? static_cast<uint32_t>(threadsPerGrid.width)  : 1u;
    const uint32_t ty = threadsPerGrid.height ? static_cast<uint32_t>(threadsPerGrid.height) : 1u;
    const uint32_t tz = threadsPerGrid.depth  ? static_cast<uint32_t>(threadsPerGrid.depth)  : 1u;
    const uint32_t lx = threadsPerThreadgroup.width  ? static_cast<uint32_t>(threadsPerThreadgroup.width)  : 1u;
    const uint32_t ly = threadsPerThreadgroup.height ? static_cast<uint32_t>(threadsPerThreadgroup.height) : 1u;
    const uint32_t lz = threadsPerThreadgroup.depth  ? static_cast<uint32_t>(threadsPerThreadgroup.depth)  : 1u;
    const uint32_t gx = (tx + lx - 1u) / lx;
    const uint32_t gy = (ty + ly - 1u) / ly;
    const uint32_t gz = (tz + lz - 1u) / lz;
    const uint32_t llx = (tx % lx) ? (tx % lx) : lx;
    const uint32_t lly = (ty % ly) ? (ty % ly) : ly;
    const uint32_t llz = (tz % lz) ? (tz % lz) : lz;
    [self a830DispatchGroupsX:gx Y:gy Z:gz localX:lx Y:ly Z:lz lastX:llx Y:lly Z:llz indirectIova:0ULL gridX:tx gridY:ty gridZ:tz];
}

- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    A830ComputeEncoderState *st = _st;
    if (st->dispatchCount > 0u) {
        const A830DirectIb1Ops ops = a830CmdBufDirectIb1Ops(_cmdBuf);
        if (a830_pm4_stream_t *s = ops.ensure(ops.ctx, 32u)) {
            a830::pm4::Pm4Writer wr(s->words + s->word_count, s->word_capacity - s->word_count);
            a830::gen8::emitA830ComputeFlush(wr);
            if (!wr.overflowed()) {
                s->word_count += wr.dwordsWritten();
                *ops.in_compute_mode = 1u;
                *ops.uche_dirty = 0u;
                ops.commit(ops.ctx);
            }
        }
    }
    [_cmdBuf a830ReleaseComputeEncoderState:st];
    _st = nullptr;
    [super endEncoding];
}

@end
