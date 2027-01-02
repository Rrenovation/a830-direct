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
    std::memset(_bufferBaseIovas, 0, sizeof(_bufferBaseIovas));
    std::memset(_bufferBaseSizes, 0, sizeof(_bufferBaseSizes));
    std::memset(_bufferBaseCpu, 0, sizeof(_bufferBaseCpu));
    std::memset(_bufferIovas, 0, sizeof(_bufferIovas));
    std::memset(_bufferSizes, 0, sizeof(_bufferSizes));
    std::memset(_bufferCpu, 0, sizeof(_bufferCpu));
    std::memset(_tgMemLengths, 0, sizeof(_tgMemLengths));
    _tgMemMask = 0u;
    _imageblockSize[0] = 0u;
    _imageblockSize[1] = 0u;
    _emittedSharedBytes = UINT32_MAX;
    for (int i = 0; i < 32; ++i) _csTextures[i] = nil;
    for (int i = 0; i < 16; ++i) _csSamplers[i] = nil;
    _boundBufMask = 0u;
    return self;
}

- (id<MTLDevice>)device { return [_cmdBuf device]; }

- (void)setComputePipelineState:(id<MTLComputePipelineState>)state {
    if (_ended) return;
    A830DirectMetalComputePipeline *pso = reinterpret_cast<A830DirectMetalComputePipeline *>(state);
    if (pso == _pipeline) return;
    _pipeline = pso;
    _pipeEmitted = NO;
    _emittedSharedBytes = UINT32_MAX;
    [_cmdBuf retainResourceIfNeeded:pso];
}

- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (_ended || index >= 32) return;
    A830DirectMetalBuffer *b = reinterpret_cast<A830DirectMetalBuffer *>(buffer);
    _bufferBaseIovas[index] = b ? [b a830Iova] : 0ULL;
    _bufferBaseSizes[index] = b ? b->_length : 0ULL;
    _bufferBaseCpu[index]   = b ? reinterpret_cast<const uint8_t *>([b contents]) : nullptr;
    _bufferIovas[index] = _bufferBaseIovas[index] ? (_bufferBaseIovas[index] + offset) : 0ULL;
    _bufferSizes[index] = (_bufferBaseSizes[index] > offset) ? (_bufferBaseSizes[index] - offset) : 0ULL;
    _bufferCpu[index]   = (_bufferBaseCpu[index] && _bufferBaseSizes[index] > offset) ? (_bufferBaseCpu[index] + offset) : nullptr;
    _boundBufMask |= (1u << index);
    [_cmdBuf retainResourceIfNeeded:b];
}

- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (_ended || index >= 32 || _bufferBaseIovas[index] == 0ULL) return;
    _bufferIovas[index] = _bufferBaseIovas[index] + offset;
    _bufferSizes[index] = (_bufferBaseSizes[index] > offset) ? (_bufferBaseSizes[index] - offset) : 0ULL;
    _bufferCpu[index]   = (_bufferBaseCpu[index] && _bufferBaseSizes[index] > offset) ? (_bufferBaseCpu[index] + offset) : nullptr;
}

- (void)setBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
    }
}

- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (_ended || index >= 32 || !bytes || length == 0) return;
    void *dst = nullptr;
    const uint64_t iova = a830AllocCmdBufScratch(_cmdBuf, static_cast<uint32_t>(length), &dst);
    if (iova && dst) std::memcpy(dst, bytes, length);
    _bufferBaseIovas[index] = iova;
    _bufferBaseSizes[index] = length;
    _bufferBaseCpu[index]   = nullptr;
    _bufferIovas[index] = iova;
    _bufferSizes[index] = length;
    _bufferCpu[index]   = nullptr;
    _boundBufMask |= (1u << index);
}

- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    if (_ended || index >= 32) return;
    A830DirectMetalTexture *t = reinterpret_cast<A830DirectMetalTexture *>(texture);
    _csTextures[index] = t;
    if (t) {
        [t a830PrepareGpuReadOnCommandBuffer:_cmdBuf];
        if ((t->_usage & MTLTextureUsageShaderWrite) != 0) {
            [t a830NoteGpuWriteOnCommandBuffer:_cmdBuf];
            _csTexWriteMask |= (1u << index);
        } else {
            _csTexWriteMask &= ~(1u << index);
        }
    } else {
        _csTexWriteMask &= ~(1u << index);
    }
    [_cmdBuf retainResourceIfNeeded:texture];
}
- (void)setTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setTexture:textures[i] atIndex:range.location + i];
    }
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    if (_ended || index >= 16) return;
    _csSamplers[index] = reinterpret_cast<A830DirectMetalSampler *>(sampler);
    [_cmdBuf retainResourceIfNeeded:sampler];
}
- (void)setSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setSamplerState:samplers[i] atIndex:range.location + i];
    }
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    if (_ended || index >= 32) return;
    _tgMemLengths[index] = static_cast<uint32_t>((length + 15u) & ~15u);
    if (length > 0) _tgMemMask |= (1u << index);
    else            _tgMemMask &= ~(1u << index);
}
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height {
    if (_ended) return;
    _imageblockSize[0] = static_cast<uint32_t>(width);
    _imageblockSize[1] = static_cast<uint32_t>(height);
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
    if (_ended || !_pipeline) return;
    // Validate threadgroup size against occupancy-derived limit before emitting any PM4.
    const uint64_t tgThreads = static_cast<uint64_t>(lx) * static_cast<uint64_t>(ly) * static_cast<uint64_t>(lz);
    if (tgThreads > static_cast<uint64_t>(_pipeline->_maxTotalThreadsPerThreadgroup)) {
        a830LogDiagOnce("[A830DirectMetal] CS threadgroup exceeds maxTotalThreads fn=%s tg=%ux%ux%u (%llu) maxTg=%lu maxWaves=%u",
                        _pipeline->_kernelName ? [_pipeline->_kernelName UTF8String] : "?",
                        lx, ly, lz, static_cast<unsigned long long>(tgThreads),
                        static_cast<unsigned long>(_pipeline->_maxTotalThreadsPerThreadgroup),
                        _pipeline->_maxWaves);
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInvalidResource
                             detail:@"A830DirectMetal compute threadgroup exceeds maxTotalThreadsPerThreadgroup"];
        return;
    }
    a830CmdBufMarkGpuWrite(_cmdBuf);

    const A830DirectIb1Ops ops = a830CmdBufDirectIb1Ops(_cmdBuf);
    if (!_ctxInited) {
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
    const uint32_t needDw = 256u + static_cast<uint32_t>(_pipeline->_immWords.size()) * 2u + 64u;
    const uint64_t prevSegIova = _cmdBuf->_directIb1SegIova;
    a830_pm4_stream_t *s = ops.ensure(ops.ctx, needDw);
    if (!s) {
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                             detail:@"A830DirectMetal compute IB1 allocation failed"];
        return;
    }
    if (_cmdBuf->_directIb1SegIova != prevSegIova) {
        _ctxInited = NO;
        _pipeEmitted = NO;
    }
    a830::pm4::Pm4Writer wr(s->words + s->word_count, s->word_capacity - s->word_count);

    if (!_ctxInited) {
        a830::gen8::emitA830ComputeContextInit(wr);
        _ctxInited = YES;
    } else if (_dispatchCount > 0u) {
        // Metal serial compute encoders guarantee implicit UCHE/cache ordering between dispatches
        // (critical for separable H->V blur kernels like D8F18H -> D8F18V).
        a830::gen8::emitA830ComputeFlush(wr);
    }

    // Compute total SLM = static shared + precomputed dynamic [[threadgroup(N)]] slots + imageblock.
    const uint32_t staticAligned = (_pipeline->_sharedBytes + 15u) & ~15u;
    uint32_t dynShared = 0u;
    const uint32_t dynCount = static_cast<uint32_t>(_pipeline->_dynTgIndices.size());
    uint32_t dynOffsets[32];
    for (uint32_t k = 0u; k < dynCount; ++k) {
        dynOffsets[k] = staticAligned + dynShared;
        dynShared += _tgMemLengths[_pipeline->_dynTgIndices[k]];
    }
    const uint64_t ibBase64 = (static_cast<uint64_t>(staticAligned) + dynShared + 15ULL) & ~15ULL;
    const uint32_t ibW = _imageblockSize[0] ? _imageblockSize[0] : (lx ? lx : 16u);
    const uint32_t ibH = _imageblockSize[1] ? _imageblockSize[1] : (ly ? ly : 16u);
    const uint32_t ibDataSz = _pipeline->_imageblockDataSize;
    const uint64_t ibBytes64 = ibDataSz ? (((static_cast<uint64_t>(ibW) * ibH * ibDataSz) + 15ULL) & ~15ULL) : 0ULL;
    if (ibBase64 > 32768ULL || ibBase64 + ibBytes64 > 32768ULL) {
        a830LogDiagOnce("[A830DirectMetal] CS SLM exceeds 32 KiB limit: ibBase=%llu ibBytes=%llu shader=%s",
                    static_cast<unsigned long long>(ibBase64),
                    static_cast<unsigned long long>(ibBytes64),
                    _pipeline->_kernelName ? [_pipeline->_kernelName UTF8String] : "?");
        return;
    }
    const uint32_t ibBase = static_cast<uint32_t>(ibBase64);
    const uint32_t ibBytes = static_cast<uint32_t>(ibBytes64);
    const uint32_t effSharedBytes = ibBase + ibBytes;
    const bool needVaTable = (dynCount >= 2u || ibDataSz > 0u || _pipeline->_usesVaTable);

    if (!_pipeEmitted || effSharedBytes != _emittedSharedBytes) {
        if (_pipeline->_pm4Bo.iova != 0ULL && _pipeline->_pm4Dwords > 0u &&
            effSharedBytes == _pipeline->_hwDesc.sharedBytes) {
            wr.emitIndirectBuffer(_pipeline->_pm4Bo.iova, _pipeline->_pm4Dwords);
        } else {
            a830::gen8::ComputePipelineHwDesc hw = _pipeline->_hwDesc;
            hw.sharedBytes = effSharedBytes;
            a830::gen8::emitA830ComputePipeline(wr, hw);
        }
        if (_pipeline->_constsUboIdx >= 0 && _pipeline->_constantDataSize > 0u) {
            a830::gen8::emitA830ComputeUboDesc(
                wr,
                static_cast<uint32_t>(_pipeline->_constsUboIdx),
                _pipeline->_shaderBo.iova + _pipeline->_constantDataOffset,
                _pipeline->_constantDataSize);
        }
        if (!_pipeline->_immWords.empty()) {
            a830::gen8::emitA830ComputePushConstants(
                wr,
                _pipeline->_immConstOffsetVec4,
                _pipeline->_immWords.data(),
                static_cast<uint32_t>(_pipeline->_immWords.size()));
        }
        _pipeEmitted = YES;
        _emittedSharedBytes = effSharedBytes;
    }

    bool indirectPreFlushed = false;
    // Upload ir3_driver_params_cs if the shader reads num_workgroups / local_group_size
    if (_pipeline->_csNumWorkgroupsConstId != a830::gen8::kInvalidRegId) {
        const uint32_t dstVec4Off = _pipeline->_csNumWorkgroupsConstId / 4u;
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
    if (_pipeline->_usesBindless && (!_pipeline->_bindings.empty() || !_pipeline->_prebakedSamplers.empty() || needVaTable)) {
        const uint32_t minSlots = 32u;
        const uint32_t numSlots = ((_pipeline->_maxDescSlot + 1u) < minSlots)
                                      ? minSlots
                                      : (((_pipeline->_maxDescSlot + 1u) + 3u) & ~3u);
        void *slabCpu = nullptr;
        const uint64_t slabIova = a830AllocCmdBufScratch(_cmdBuf, numSlots * 64u, &slabCpu);
        if (slabIova && slabCpu) {
            auto *slots = reinterpret_cast<uint32_t *>(slabCpu);
            for (const auto &b : _pipeline->_bindings) {
                if (b.desc_set != 0u || b.desc_slot >= numSlots) continue;
                uint32_t *dstDw = slots + b.desc_slot * 16u;
                if (b.kind == A830_AIR_BIND_BUFFER_CONSTANT && b.metal_index < 32u) {
                    uint64_t va = _bufferIovas[b.metal_index];
                    uint64_t sz = _bufferSizes[b.metal_index];
                    if (va) {
                        if (sz == 0ULL) sz = b.buffer_size ? b.buffer_size : 16ULL;
                        if ((va & 0xFULL) != 0ULL && _bufferCpu[b.metal_index] != nullptr) {
                            const uint64_t wantSz = b.buffer_size
                                ? std::min<uint64_t>(sz, static_cast<uint64_t>(b.buffer_size))
                                : std::min<uint64_t>(sz, 65536ULL);
                            const uint64_t copyLen = wantSz ? wantSz : 16ULL;
                            void *stagedCpu = nullptr;
                            const uint64_t staged = a830AllocCmdBufScratch(_cmdBuf, static_cast<uint32_t>(copyLen), &stagedCpu);
                            if (staged && stagedCpu) {
                                std::memcpy(stagedCpu, _bufferCpu[b.metal_index], static_cast<size_t>(copyLen));
                                va = staged;
                                sz = copyLen;
                            }
                        }
                        if (!a830::gen8::packA830UboDescriptor(va, sz, dstDw)) {
                            a830LogDiagOnce("[A830DirectMetal] CS FAIL-FAST: UBO pack failed fn=%s slot=%u va=0x%llx sz=%llu",
                                        _pipeline->_kernelName ? [_pipeline->_kernelName UTF8String] : "?",
                                        b.metal_index, (unsigned long long)va, (unsigned long long)sz);
                            return;
                        }
                    } else {
                        std::memset(dstDw, 0, sizeof(uint32_t) * 16u);
                    }
                } else if (b.kind == A830_AIR_BIND_BUFFER_DEVICE && b.metal_index < 32u) {
                    const uint64_t va = _bufferIovas[b.metal_index];
                    uint64_t sz = _bufferSizes[b.metal_index];
                    if (va) {
                        if (sz == 0ULL) sz = b.buffer_size ? b.buffer_size : 16ULL;
                        if (!a830::gen8::packA830SsboDescriptor(va, sz, dstDw)) {
                            a830LogDiagOnce("[A830DirectMetal] CS FAIL-FAST: SSBO pack failed fn=%s slot=%u va=0x%llx sz=%llu",
                                        _pipeline->_kernelName ? [_pipeline->_kernelName UTF8String] : "?",
                                        b.metal_index, (unsigned long long)va, (unsigned long long)sz);
                            return;
                        }
                    } else {
                        std::memset(dstDw, 0, sizeof(uint32_t) * 16u);
                    }
                } else if (b.kind == A830_AIR_BIND_TEXTURE && b.metal_index < 32u) {
                    A830DirectMetalTexture *t = _csTextures[b.metal_index];
                    if (!t) {
                        std::memcpy(dstDw, a830NullTextureDesc(), sizeof(uint32_t) * 16u);
                    } else if (![t a830NeedsCpuSync] && t->_hwTexDescValid && t->_hwTexDescLayoutGen == t->_backing->_layoutGen) {
                        std::memcpy(dstDw, t->_hwTexDesc, sizeof(uint32_t) * 16u);
                    } else if (![t a830PackTextureDescriptor:dstDw]) {
                        a830LogDiagOnce("[A830DirectMetal] CS FAIL-FAST: texture desc pack failed fn=%s slot=%u %lux%lu fmt=%lu",
                                    _pipeline->_kernelName ? [_pipeline->_kernelName UTF8String] : "?",
                                    b.metal_index, (unsigned long)t->_width, (unsigned long)t->_height,
                                    (unsigned long)t->_pixelFormat);
                        return;
                    }
                } else if (b.kind == A830_AIR_BIND_SAMPLER && b.metal_index < 16u) {
                    A830DirectMetalSampler *s = _csSamplers[b.metal_index];
                    std::memcpy(dstDw, s ? s->_hwDesc : a830DefaultSamplerDesc(), sizeof(uint32_t) * 16u);
                } else if (b.kind == A830_AIR_BIND_TEX_MIP_TABLE) {
                    A830DirectMetalTexture *t = _csTextures[b.metal_index];
                    const uint32_t *const nullTexDw = a830NullTextureDesc();
                    const uint32_t validMips = t ? std::min<uint32_t>(b.buffer_size, static_cast<uint32_t>(t->_mipmapLevelCount)) : 0u;
                    for (uint32_t m = 0u; m < b.buffer_size; ++m) {
                        uint32_t *mipDst = slots + (b.desc_slot + m) * 16u;
                        if (m < validMips) {
                            if (![t a830PackStorageDescriptorForMipLevel:m outDwords:mipDst]) {
                                a830LogDiagOnce("[A830DirectMetal] CS FAIL-FAST: mip-table pack failed fn=%s tex=%u mip=%u %lux%lu fmt=%lu",
                                                _pipeline->_kernelName ? [_pipeline->_kernelName UTF8String] : "?",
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
                    vaTbl[2u * i + 0u] = static_cast<uint32_t>(_bufferIovas[i] & 0xFFFFFFFFULL);
                    vaTbl[2u * i + 1u] = static_cast<uint32_t>(_bufferIovas[i] >> 32);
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
            for (const auto &ps : _pipeline->_prebakedSamplers) {
                if (ps.descSlot >= numSlots) continue;
                std::memcpy(slots + ps.descSlot * 16u, ps.hwDesc, sizeof(ps.hwDesc));
            }
            __atomic_thread_fence(__ATOMIC_RELEASE);
            a830::gen8::emitA830ComputeBindlessBase(wr, 0u, slabIova);
        }
    }

    if (_csTexWriteMask != 0u) {
        uint32_t m = _csTexWriteMask;
        while (m) {
            const uint32_t i = static_cast<uint32_t>(__builtin_ctz(m));
            m &= (m - 1u);
            A830TextureBacking *bk = _csTextures[i]->_backing;
            [_cmdBuf markDirtyRtIova:([bk isGpuRotated] ? bk->_physBo.iova : bk->_bo.iova) isDepth:NO];
        }
    }

    if (__builtin_expect(gA830TraceFilter.active ||
                           ((a830RuntimeCtrlFlags(a830QueueStat(a830CmdBufQueue(_cmdBuf))) & A830_CTRL_LOG_COMPUTE) != 0u), 0)) {
        A830DirectMetalTexture *bt = nil;
        for (uint32_t i = 0u; i < 32u; ++i) {
            A830DirectMetalTexture *t = _csTextures[i];
            if (t && a830DbgMatchFilter(static_cast<uint32_t>(t->_width), static_cast<uint32_t>(t->_height),
                                        t->_backing->_iosurface ? IOSurfaceGetID(t->_backing->_iosurface) : 0u)) { bt = t; break; }
        }
        if (bt || !gA830TraceFilter.active) {
            A830TextureBacking *bk = bt ? bt->_backing : nil;
            a830LogDiag("[A830-CS] pid=%d fn=%s grid=%ux%ux%u tg=%ux%ux%u tex=%ux%u fmt=%u tile=%u ubwc=%u sid=%u maxTg=%lu mw=%u fr=%d hr=%d br=%u sh=%u/%u",
                static_cast<int>(getpid()), _pipeline->_kernelName ? [_pipeline->_kernelName UTF8String] : "?",
                gx, gy, gz, lx, ly, lz, bt ? (unsigned)bt->_width : 0u, bt ? (unsigned)bt->_height : 0u,
                bt ? (unsigned)bt->_pixelFormat : 0u, (bk && bk->_layout.tile_mode == A830_TILE_6_3) ? 1u : 0u,
                (bk && bk->_layout.ubwc) ? 1u : 0u, (bk && bk->_iosurface) ? IOSurfaceGetID(bk->_iosurface) : 0u,
                static_cast<unsigned long>(_pipeline->_maxTotalThreadsPerThreadgroup), _pipeline->_maxWaves,
                static_cast<int>(static_cast<int32_t>(_pipeline->_hwDesc.maxFullReg)),
                static_cast<int>(static_cast<int32_t>(_pipeline->_hwDesc.maxHalfReg)),
                static_cast<unsigned>(_pipeline->_hwDesc.branchstack),
                static_cast<unsigned>(_pipeline->_sharedBytes), static_cast<unsigned>(effSharedBytes));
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
    _dispatchCount++;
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
    if (_dispatchCount > 0u) {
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
    [super endEncoding];
}

@end
