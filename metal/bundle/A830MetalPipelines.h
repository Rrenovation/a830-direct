// SPDX-License-Identifier: MIT
// Compute and render pipeline state interfaces.
#pragma once

#include "A830MetalTypes.h"
#include "a830_gen8_regs.hpp"
#include "pm4_a830.hpp"
#include "a830_pm4/a830_mtl_bridge.hpp"
#include "a830_pm4/pso_sds_a830.h"
#include "air_to_nir/air_to_nir_cabi.h"

@interface A830DirectMetalComputePipeline : _MTLComputePipelineState {
@public
    __weak A830DirectMetalDevice *_device;
    io_connect_t                  _conn;
    uint32_t                      _ctxHandle;
    A830BoAllocation              _shaderBo;   // 128B-aligned Adreno 830v2 Gen8 ISA BO
    A830BoAllocation              _pm4Bo;      // Pre-baked SP_CS_* PM4 state block BO
    A830BoAllocation              _pvtBo;      // Optional spill/scratch BO if pvtmem_size > 0
    uint32_t                      _pm4Dwords;
    a830::gen8::ComputePipelineHwDesc _hwDesc;
    uint32_t                      _bufSlotMask;
    uint32_t                      _maxBufSlot;
    uint32_t                      _sharedBytes;
    uint32_t                      _imageblockDataSize;
    BOOL                          _usesVaTable;
    uint32_t                      _csNumWorkgroupsConstId;
    uint32_t                      _csWgSizeConstId;
    int32_t                       _constsUboIdx;
    uint32_t                      _constantDataOffset;
    uint32_t                      _constantDataSize;
    uint32_t                      _immConstOffsetVec4;
    std::vector<uint32_t>         _immWords;
    std::vector<A830AirBinding>     _bindings;
    std::vector<A830PrebakedInlineSampler> _prebakedSamplers;
    std::vector<uint32_t>         _dynTgIndices;
    uint32_t                      _maxDescSlot;
    BOOL                          _usesBindless;
    BOOL                          _usesSimdgroupMatrix;
    BOOL                          _cacheHit;
    NSString                     *_kernelName;
    NSUInteger                    _maxTotalThreadsPerThreadgroup; // Cold-path occupancy limit (<= 1024)
    uint32_t                      _maxWaves;                      // Computed hardware max waves per SP
}
- (id<MTLDevice>)device;
- (NSUInteger)maxTotalThreadsPerThreadgroup;
- (NSUInteger)threadExecutionWidth;
- (NSUInteger)staticThreadgroupMemoryLength;
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)dims;
- (BOOL)supportIndirectCommandBuffers;
- (NSUInteger)uniqueIdentifier;
- (NSUInteger)resourceIndex;
@end

@interface A830DirectMetalRenderPipeline : _MTLRenderPipelineState {
@public
    __weak A830DirectMetalDevice *_device;
    io_connect_t                  _conn;
    uint32_t                      _ctxHandle;
    A830BoAllocation              _vsBo;
    A830BoAllocation              _fsBo;
    A830BoAllocation              _vsPvtBo;
    A830BoAllocation              _fsPvtBo;
    A830BoAllocation              _pm4Bo;
    uint64_t                      _sdsIova;
    uint32_t                      _sdsDwords;
    uint64_t                      _bsSdsIova;
    uint32_t                      _bsSdsWords;
    bool                          _binnable;
    a830::pm4::PrebakedPsoHeader  _psoHeader;
    a830::pm4::A830RenderPipelineBundle _pipeBundle;
    a830_ir3_shader_t             _vsIr3;
    a830_ir3_shader_t             _fsIr3;
    a830_pso_draw_template_t      _psoDrawTemplate;
    a830_pm4_cabi_const_span_t    _vsImmSpan;
    a830_pm4_cabi_const_span_t    _fsImmSpan;
    uint8_t                       _fbNtex;
    uint8_t                       _singlePrimCat;
    uint32_t                      _psoMrtMask;
    A830AirVsFsLinkage              _linkage;
    std::vector<A830AirBinding>     _vsBindings;
    std::vector<A830AirBinding>     _fsBindings;
    std::vector<A830AirInlineSamplerInfo> _vsInlineSamplers;
    std::vector<A830AirInlineSamplerInfo> _fsInlineSamplers;
    std::vector<A830PrebakedInlineSampler> _vsPrebakedSamplers;
    std::vector<A830PrebakedInlineSampler> _fsPrebakedSamplers;
    std::vector<A830VfdBindingSpec>     _vfdBindings;
    std::vector<A830VfdAttrSpec>        _vfdAttrs;
    std::vector<uint32_t>         _vsImmWords;
    uint32_t                      _vsImmOffsetVec4;
    int32_t                       _vsConstsUboIdx;
    uint32_t                      _vsConstDataOffset;
    uint32_t                      _vsConstDataSize;
    std::vector<uint32_t>         _fsImmWords;
    uint32_t                      _fsImmOffsetVec4;
    int32_t                       _fsConstsUboIdx;
    uint32_t                      _fsConstDataOffset;
    uint32_t                      _fsConstDataSize;
    uint32_t                      _vsMaxDescSlot;
    uint32_t                      _fsMaxDescSlot;
    BOOL                          _vsHasBindless;
    BOOL                          _fsHasBindless;
    uint32_t                      _vsIr3Bytes;
    uint32_t                      _fsIr3Bytes;
    BOOL                          _hasRealShaders;
    BOOL                          _vsCacheHit;
    BOOL                          _fsCacheHit;
    NSString                     *_vsName;
    NSString                     *_fsName;
}
- (id<MTLDevice>)device;
- (NSUInteger)maxTotalThreadsPerThreadgroup;
- (BOOL)threadgroupSizeMatchesTileSize;
- (NSUInteger)imageblockSampleLength;
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)dims;
- (BOOL)supportIndirectCommandBuffers;
- (id)newVertexShaderDebugInfo;
- (id)newFragmentShaderDebugInfo;
- (NSUInteger)uniqueIdentifier;
- (NSUInteger)resourceIndex;
@end
