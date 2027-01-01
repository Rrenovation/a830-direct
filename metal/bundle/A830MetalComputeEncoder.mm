// SPDX-License-Identifier: MIT
// A830DirectMetalComputeEncoder direct PM4 compute encoding.
#include "A830MetalInternal.h"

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
    [_cmdBuf flushPendingBatch];
    _ibSlice = [cmdBuf->_queue allocIbSlice:8192u forCmdBuf:cmdBuf];
    _writer.reset(_ibSlice.cpuPtr, _ibSlice.capacityDwords);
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
    const uint64_t iova = [_cmdBuf->_queue stageInlineBytes:bytes length:length forCmdBuf:_cmdBuf];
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
    a830::gen8::emitA830ComputeFlush(_writer);
}

- (void)a830DispatchGroupsX:(uint32_t)gx Y:(uint32_t)gy Z:(uint32_t)gz
                     localX:(uint32_t)lx Y:(uint32_t)ly Z:(uint32_t)lz
                      lastX:(uint32_t)llx Y:(uint32_t)lly Z:(uint32_t)llz
               indirectIova:(uint64_t)indirectIova
                     gridX:(uint32_t)gridX
                     gridY:(uint32_t)gridY
                     gridZ:(uint32_t)gridZ {
    if (_ended || !_pipeline || !_ibSlice.valid()) return;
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
    _cmdBuf->_hasGpuBufferWrites = YES;

    if (!_ctxInited) {
        a830::gen8::emitA830ComputeContextInit(_writer);
        _ctxInited = YES;
    } else if (_dispatchCount > 0u) {
        // Metal serial compute encoders guarantee implicit UCHE/cache ordering between dispatches
        // (critical for separable H->V blur kernels like D8F18H -> D8F18V).
        a830::gen8::emitA830ComputeFlush(_writer);
    }

    // Compute total SLM = static shared + dynamic setThreadgroupMemoryLength:atIndex: + imageblock.
    // Dynamic [[threadgroup(N)]] slot order follows compiler's argument scan order
    // (NM_AIR_BIND_BUFFER_THREADGROUP appearance order in _pipeline->_bindings), NOT index-sorted mask.
    uint32_t dynShared = 0u;
    uint32_t dynCount  = 0u;
    uint32_t dynOffsets[32]{};
    uint32_t dynIndices[32]{};
    const uint32_t staticAligned = (_pipeline->_sharedBytes + 15u) & ~15u;
    auto pushDynTgSlot = [&](uint32_t idx) {
        if (idx >= 32u || dynCount >= 32u) return;
        for (uint32_t k = 0u; k < dynCount; ++k) {
            if (dynIndices[k] == idx) return;
        }
        dynIndices[dynCount] = idx;
        dynOffsets[dynCount] = staticAligned + dynShared;
        ++dynCount;
        dynShared += _tgMemLengths[idx];
    };
    for (const auto &b : _pipeline->_bindings) {
        if (b.kind == NM_AIR_BIND_BUFFER_THREADGROUP) {
            pushDynTgSlot(b.metal_index);
        }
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
            _writer.emitIndirectBuffer(_pipeline->_pm4Bo.iova, _pipeline->_pm4Dwords);
        } else {
            a830::gen8::ComputePipelineHwDesc hw = _pipeline->_hwDesc;
            hw.sharedBytes = effSharedBytes;
            a830::gen8::emitA830ComputePipeline(_writer, hw);
        }
        if (_pipeline->_constsUboIdx >= 0 && _pipeline->_constantDataSize > 0u) {
            a830::gen8::emitA830ComputeUboDesc(
                _writer,
                static_cast<uint32_t>(_pipeline->_constsUboIdx),
                _pipeline->_shaderBo.iova + _pipeline->_constantDataOffset,
                _pipeline->_constantDataSize);
        }
        if (!_pipeline->_immWords.empty()) {
            a830::gen8::emitA830ComputePushConstants(
                _writer,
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
            const uint64_t slabIova = [_cmdBuf->_queue allocScratchSlab:64u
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
            if (!_writer.reserve(3u)) return;
            _writer.emitRaw(a830::pm4::pkt7Header(a830::pm4::kCpEventWrite7, 1u));
            _writer.emitRaw(a830::gen8::kA8EvCacheClean);
            _writer.emitWaitForIdle();

            // Copy 3 dwords (threadgroupsPerGrid[0..2]) from indirectIova to slab[0..2] via CP_MEM_TO_MEM (0x73).
            if (!_writer.reserve(18u)) return;
            for (uint32_t wIdx = 0u; wIdx < 3u; ++wIdx) {
                const uint64_t dstAddr = slabIova + static_cast<uint64_t>(wIdx) * 4ULL;
                const uint64_t srcAddr = indirectIova + static_cast<uint64_t>(wIdx) * 4ULL;
                _writer.emitRaw(a830::pm4::pkt7Header(0x73u, 5u));
                _writer.emitRaw(0u);
                _writer.emitRaw(static_cast<uint32_t>(dstAddr & 0xFFFFFFFFULL));
                _writer.emitRaw(static_cast<uint32_t>(dstAddr >> 32));
                _writer.emitRaw(static_cast<uint32_t>(srcAddr & 0xFFFFFFFFULL));
                _writer.emitRaw(static_cast<uint32_t>(srcAddr >> 32));
            }

            // Mesa 3-step sync after indirect CP_MEM_TO_MEM (tu_cmd_buffer.cc:9780-9782):
            // CP_WAIT_MEM_WRITES -> CACHE_INVALIDATE7 -> WFI (CP_MEM_TO_MEM implicitly performs CP_WAIT_FOR_ME).
            if (!_writer.reserve(6u)) return;
            _writer.emitRaw(a830::pm4::pkt7Header(0x12u, 0u)); // CP_WAIT_MEM_WRITES (0x12)
            _writer.emitRaw(a830::pm4::pkt7Header(a830::pm4::kCpEventWrite7, 1u));
            _writer.emitRaw(a830::gen8::kA8EvCacheInvalidate7);
            _writer.emitWaitForIdle();

            // Load 3 vec4 (12 dwords) from 16B-aligned slabIova into CS constant registers at dstVec4Off.
            const uint32_t loadDw0 = (dstVec4Off & 0x3FFFu) |
                                     (static_cast<uint32_t>(a830::gen8::kStConstants) << 14) |
                                     (static_cast<uint32_t>(a830::gen8::kSsIndirect)  << 16) |
                                     (static_cast<uint32_t>(a830::gen8::kSbCsShader)  << 18) |
                                     (3u                                              << 22); // NUM_UNIT = 3 vec4s
            _writer.emitRaw(a830::pm4::pkt7Header(a830::pm4::kCpLoadState6Frag, 3u));
            _writer.emitRaw(loadDw0);
            _writer.emitRaw(static_cast<uint32_t>(slabIova & 0xFFFFFFFFULL));
            _writer.emitRaw(static_cast<uint32_t>(slabIova >> 32));
            indirectPreFlushed = true;
        } else {
            const uint32_t dp[12] = {
                gx, gy, gz, 3u,
                gridX, gridY, gridZ, 64u, // air_to_nir.cpp:2215 uses base_group for [[threads_per_grid]]
                lx, ly, lz, 6u,
            };
            a830::gen8::emitA830ComputePushConstants(
                _writer, dstVec4Off, dp, 12u);
        }
    }

    // Pack Adreno 830 Gen8 64B bindless descriptors for all active buffer/texture/sampler bindings!
    if (_pipeline->_usesBindless && (!_pipeline->_bindings.empty() || !_pipeline->_inlineSamplers.empty() || needVaTable)) {
        const uint32_t minSlots = 32u;
        const uint32_t numSlots = ((_pipeline->_maxDescSlot + 1u) < minSlots)
                                      ? minSlots
                                      : (((_pipeline->_maxDescSlot + 1u) + 3u) & ~3u);
        void *slabCpu = nullptr;
        const uint64_t slabIova = [_cmdBuf->_queue allocScratchSlab:(numSlots * 64u)
                                                          outCpuPtr:&slabCpu
                                                           zeroInit:YES
                                                          forCmdBuf:_cmdBuf];
        if (slabIova && slabCpu) {
            auto *slots = reinterpret_cast<uint32_t *>(slabCpu);
            for (const auto &b : _pipeline->_bindings) {
                if (b.desc_set != 0u || b.desc_slot >= numSlots) continue;
                uint32_t *dstDw = slots + b.desc_slot * 16u;
                if (b.kind == NM_AIR_BIND_BUFFER_CONSTANT && b.metal_index < 32u) {
                    uint64_t va = _bufferIovas[b.metal_index];
                    uint64_t sz = _bufferSizes[b.metal_index];
                    if (va) {
                        if (sz == 0ULL) sz = b.buffer_size ? b.buffer_size : 16ULL;
                        if ((va & 0xFULL) != 0ULL && _bufferCpu[b.metal_index] != nullptr) {
                            const uint64_t wantSz = b.buffer_size
                                ? std::min<uint64_t>(sz, static_cast<uint64_t>(b.buffer_size))
                                : std::min<uint64_t>(sz, 65536ULL);
                            const uint64_t copyLen = wantSz ? wantSz : 16ULL;
                            const uint64_t staged = [_cmdBuf->_queue stageInlineBytes:_bufferCpu[b.metal_index]
                                                                               length:static_cast<NSUInteger>(copyLen)
                                                                            forCmdBuf:_cmdBuf];
                            if (staged) { va = staged; sz = copyLen; }
                        }
                        if (!a830::gen8::packA830UboDescriptor(va, sz, dstDw)) {
                            a830LogDiagOnce("[A830DirectMetal] CS FAIL-FAST: UBO pack failed fn=%s slot=%u va=0x%llx sz=%llu",
                                        _pipeline->_kernelName ? [_pipeline->_kernelName UTF8String] : "?",
                                        b.metal_index, (unsigned long long)va, (unsigned long long)sz);
                            return;
                        }
                    }
                } else if (b.kind == NM_AIR_BIND_BUFFER_DEVICE && b.metal_index < 32u) {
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
                    }
                } else if (b.kind == NM_AIR_BIND_TEXTURE && b.metal_index < 32u) {
                    A830DirectMetalTexture *t = _csTextures[b.metal_index];
                    if (!t) {
                        (void)nm_a830_pack_null_texture_descriptor(dstDw);
                    } else if (![t a830PackTextureDescriptor:dstDw]) {
                        a830LogDiagOnce("[A830DirectMetal] CS FAIL-FAST: texture desc pack failed fn=%s slot=%u %lux%lu fmt=%lu",
                                    _pipeline->_kernelName ? [_pipeline->_kernelName UTF8String] : "?",
                                    b.metal_index, (unsigned long)t->_width, (unsigned long)t->_height,
                                    (unsigned long)t->_pixelFormat);
                        return;
                    }
                } else if (b.kind == NM_AIR_BIND_SAMPLER && b.metal_index < 16u) {
                    A830DirectMetalSampler *s = _csSamplers[b.metal_index];
                    if (s) {
                        std::memcpy(dstDw, s->_hwDesc, sizeof(uint32_t) * 16u);
                    } else {
                        NmA830SamplerDescParams defS{};
                        defS.min_filter = 1u; defS.mag_filter = 1u; defS.max_anisotropy = 1u;
                        defS.addr_s = NM_A740_ADDR_CLAMP_TO_EDGE;
                        defS.addr_t = NM_A740_ADDR_CLAMP_TO_EDGE;
                        defS.addr_r = NM_A740_ADDR_CLAMP_TO_EDGE;
                        defS.lod_max_clamp = 16.0f;
                        (void)nm_a830_pack_sampler_descriptor(&defS, dstDw);
                    }
                } else if (b.kind == NM_AIR_BIND_TEX_MIP_TABLE && b.metal_index < 32u) {
                    if (b.buffer_size > numSlots - b.desc_slot) {
                        a830LogDiagOnce("[A830DirectMetal] CS FAIL-FAST: mip-table out of range fn=%s slot=%u cnt=%u numSlots=%u",
                                        _pipeline->_kernelName ? [_pipeline->_kernelName UTF8String] : "?",
                                        b.desc_slot, b.buffer_size, numSlots);
                        [_cmdBuf markEncodingError:MTLCommandBufferErrorInvalidResource
                                             detail:@"A830DirectMetal compute mip-table out of range"];
                        return;
                    }
                    A830DirectMetalTexture *t = _csTextures[b.metal_index];
                    uint32_t nullTexDw[16];
                    if (!t || b.buffer_size > static_cast<uint32_t>(t->_mipmapLevelCount)) {
                        (void)nm_a830_pack_null_texture_descriptor(nullTexDw);
                    }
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
                            std::memcpy(mipDst, nullTexDw, sizeof(nullTexDw));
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
                const uint64_t tblVa = [_cmdBuf->_queue stageInlineBytes:vaTbl length:sizeof(vaTbl) forCmdBuf:_cmdBuf];
                if (tblVa) {
                    a830::gen8::packA830UboDescriptor(tblVa, sizeof(vaTbl), slots + 31u * 16u);
                }
            }
            for (const auto &is : _pipeline->_inlineSamplers) {
                if (is.desc_set != 0u || is.desc_slot >= numSlots) continue;
                auto mapAirAddr = [](uint32_t a) -> uint32_t {
                    switch (a) {
                    case 0u: return NM_A740_ADDR_CLAMP_TO_BORDER; // AIR clamp_to_zero
                    case 1u: return NM_A740_ADDR_CLAMP_TO_EDGE;   // AIR clamp_to_edge
                    case 2u: return NM_A740_ADDR_REPEAT;          // AIR repeat
                    case 3u: return NM_A740_ADDR_MIRROR_REPEAT;   // AIR mirrored_repeat
                    case 4u: return NM_A740_ADDR_CLAMP_TO_BORDER; // AIR clamp_to_border
                    case 5u: return NM_A740_ADDR_MIRROR_CLAMP;    // AIR mirrored_clamp_to_edge
                    default: return NM_A740_ADDR_CLAMP_TO_EDGE;
                    }
                };
                auto mapAirCmp = [](uint32_t c) -> uint32_t {
                    switch (c) {
                    case 0u: return NM_COMPARE_NEVER;
                    case 1u: return NM_COMPARE_LESS;
                    case 2u: return NM_COMPARE_LESS_EQUAL;
                    case 3u: return NM_COMPARE_GREATER;
                    case 4u: return NM_COMPARE_GREATER_EQUAL;
                    case 5u: return NM_COMPARE_EQUAL;
                    case 6u: return NM_COMPARE_NOT_EQUAL;
                    default: return NM_COMPARE_ALWAYS;
                    }
                };
                const bool anyZeroBorder = (is.address_s == 0u || is.address_t == 0u || is.address_r == 0u);
                NmA830SamplerDescParams sp{};
                sp.min_filter = is.min_filter; sp.mag_filter = is.mag_filter; sp.mip_filter = is.mip_filter;
                sp.max_anisotropy = is.max_anisotropy ? is.max_anisotropy : 1u;
                sp.addr_s = mapAirAddr(is.address_s);
                sp.addr_t = mapAirAddr(is.address_t);
                sp.addr_r = mapAirAddr(is.address_r);
                sp.compare_enable = (is.compare_func < 8u) ? 1u : 0u;
                sp.compare_func = mapAirCmp(is.compare_func);
                sp.unnormalized_coords = is.unnormalized_coords;
                sp.border_color = anyZeroBorder ? NM_A740_BORDER_TRANSPARENT_BLACK : is.border_color;
                sp.lod_min_clamp = is.lod_min; sp.lod_max_clamp = is.lod_max;
                (void)nm_a830_pack_sampler_descriptor(&sp, slots + is.desc_slot * 16u);
            }
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            a830::gen8::emitA830ComputeBindlessBase(_writer, 0u, slabIova);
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

    if (__builtin_expect(gA830TraceFilter.active || (gA830DbgMask & A830_DBG_COMPUTE) != 0u, 0)) {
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
        a830::gen8::emitA830ComputeDispatchIndirect(_writer, indirectIova, lx, ly, lz, indirectPreFlushed);
    } else {
        a830::gen8::emitA830ComputeDispatchNonUniform(_writer, gx, gy, gz, lx, ly, lz, llx, lly, llz);
    }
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
    if (_dispatchCount > 0u && !_writer.overflowed()) {
        a830::gen8::emitA830ComputeFlush(_writer);
        A830RecordedIb rec{};
        rec.ib1Iova   = _ibSlice.iova;
        rec.ib1Dwords = _writer.dwordsWritten();
        [_cmdBuf appendIb:rec];
    }
    [super endEncoding];
}

@end
