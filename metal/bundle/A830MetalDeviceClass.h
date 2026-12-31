// SPDX-License-Identifier: MIT
// A830DirectMetalDevice principal class interface and PSO factory categories.
#pragma once

#include "A830MetalInternal.h"
#include "X1EAirCompilerPool.hpp"

@interface A830DirectMetalDevice : _MTLDevice {
@public
    io_service_t                     _acceleratorService;
    io_connect_t                     _boConn;    // Single process A830DirectUserClient
    uint32_t                         _boCtxHandle;
    A830CreateContextReply           _boCtxReply;
    BOOL                             _primaryCtxAdopted;
    __weak A830DirectMetalCommandQueue *_primaryQueue;
    std::atomic<uint64_t>            _primaryNextFence;
    std::mutex                       _ctxAdoptLock;
    uint64_t                         _registryID;
    x1e_air_pool::AirCompilerPool<NmAirCompiler> _airCompilerPool;
    BOOL                             _airCompilerPoolReady;
    std::string                      _airCacheDir;
    std::atomic<uint64_t>            _allocatedBytes;
    A830TargetDeviceArch             _targetArch;
    BOOL                             _assertionsEnabled;
    BOOL                             _gpuCoherent;
    BOOL                             _ubwc5Capable;
    uint64_t                         _procMemLimitBytes;
    uint64_t                         _boPoolMaxBytes;
    size_t                           _boPoolMaxEntries;
    uint64_t                         _iosurfIdleMaxBytes;
    size_t                           _iosurfIdleMaxEntries;
    uint64_t                         _airIdleTeardownNs;
    dispatch_source_t                _memPressureSource;
    std::mutex                       _backingLock;
    NSMapTable<NSNumber *, A830TextureBacking *> *_backingTable;
    std::mutex                       _boPoolLock;
    std::vector<A830BoAllocation>    _boPool;
    uint64_t                         _boPoolBytes;
    struct A830CachedIOSurfaceEntry {
        uint32_t                  surfId;
        uint64_t                  allocSize;
        IOSurfaceRef              surf;
        A830BoAllocation          bo;
        A830ImportedSurfaceLayout kernelLayout;
        uint32_t                  observedLayoutEpoch;
        uint32_t                  liveRefs;
        uint64_t                  lastUseSeq;
    };
    std::mutex                       _iosurfCacheLock;
    std::vector<A830CachedIOSurfaceEntry> _iosurfCache;
    uint64_t                         _iosurfCacheSeq;
    struct A830GpuYuvPipeline {
        bool                              ready = false;
        bool                              failed = false;
        A830BoAllocation                  shaderBo{};
        a830::gen8::ComputePipelineHwDesc hwDesc{};
    };
    std::mutex                       _yuvPipeLock;
    A830GpuYuvPipeline               _yuvPipelines[2]; // [0]=8-bit NV12->BGRA8, [1]=10-bit P010->RGBA16
    struct A830EventSlab {
        A830BoAllocation bo{};
        uint64_t         usedMask = 0ULL;
    };
    std::mutex                       _eventSlotLock;
    std::vector<A830EventSlab>       _eventSlabs;
    std::vector<uint32_t>            _eventFreeSlots;
}
- (instancetype)initWithAcceleratorPort:(io_service_t)port;
- (io_connect_t)boConnection;
- (uint32_t)boContextHandle;
- (void)a830HandleMemoryPressure:(dispatch_source_memorypressure_flags_t)flags;
- (BOOL)a830AllocEventSlotOutIova:(uint64_t *)outIova outCpuPtr:(uint64_t **)outCpu outSlotId:(uint32_t *)outId;
- (void)a830FreeEventSlot:(uint32_t)slotId;
- (BOOL)a830AcquireIOSurfaceBo:(IOSurfaceRef)surface
                          conn:(io_connect_t)conn
                     ctxHandle:(uint32_t)ctxHandle
                         outBo:(A830BoAllocation *)outBo
                      outCached:(BOOL *)outCached;
- (BOOL)a830AcquireIOSurfaceBo:(IOSurfaceRef)surface
                          conn:(io_connect_t)conn
                     ctxHandle:(uint32_t)ctxHandle
                         flags:(uint32_t)importFlags
                         outBo:(A830BoAllocation *)outBo
                      outCached:(BOOL *)outCached
                      outLayout:(A830ImportedSurfaceLayout *)outLayout;
- (BOOL)a830RefreshIOSurfaceLayout:(IOSurfaceRef)surface
                              conn:(io_connect_t)conn
                         ctxHandle:(uint32_t)ctxHandle
                         outLayout:(A830ImportedSurfaceLayout *)outLayout;
- (void)a830ReleaseIOSurfaceBo:(uint32_t)surfId
                        handle:(uint64_t)boHandle;
- (BOOL)a830AcquirePooledBo:(uint64_t)sizeBytes
                      flags:(uint32_t)flags
                       conn:(io_connect_t)conn
                  ctxHandle:(uint32_t)ctxHandle
                   zeroInit:(BOOL)zeroInit
                      outBo:(A830BoAllocation *)outBo;
- (void)a830ReleasePooledBo:(A830BoAllocation &)bo
                       conn:(io_connect_t)conn
                  ctxHandle:(uint32_t)ctxHandle;
- (BOOL)tryAdoptPrimaryContext:(A830CreateContextReply *)outReply forQueue:(A830DirectMetalCommandQueue *)q;
- (void)releasePrimaryContextForQueue:(A830DirectMetalCommandQueue *)q;
- (A830DirectMetalCommandQueue *)primaryQueue;
- (A830TextureBacking *)a830AcquireCpuBackingForKey:(uint64_t)key
                                        adapterKind:(A830TextureAdapterKind)kind
                                          iosurface:(IOSurfaceRef)surface
                                              plane:(NSUInteger)plane
                                              width:(NSUInteger)w
                                             height:(NSUInteger)h
                                        bytesPerRow:(NSUInteger)bpr
                                             rawBpr:(NSUInteger)rawBpr
                                     rawPlaneOffset:(uint64_t)rawPlaneOff
                                       plane1Offset:(uint64_t)p1Off
                                          plane1Bpr:(uint32_t)p1Bpr
                                       rawPlane1Bpr:(NSUInteger)rawP1Bpr
                                       plane1Height:(NSUInteger)p1H
                                        rgb2pFormat:(uint32_t)rgb2pFmt
                                               conn:(io_connect_t)conn
                                          ctxHandle:(uint32_t)ctxHandle;
- (BOOL)a830GetYuvToRgbPipeline10Bit:(BOOL)is10Bit
                             outDesc:(a830::gen8::ComputePipelineHwDesc *)outDesc;
- (A830TextureBacking *)a830AcquireGpuYuvBackingForKey:(uint64_t)key
                                             iosurface:(IOSurfaceRef)surface
                                         nmPixelFormat:(uint16_t)nmFmt
                                                 width:(NSUInteger)w
                                                height:(NSUInteger)h
                                                dstBpr:(NSUInteger)dstBpr
                                            plane0Off:(uint64_t)p0Off
                                             rawP0Bpr:(NSUInteger)rawP0Bpr
                                            plane1Off:(uint64_t)p1Off
                                             rawP1Bpr:(NSUInteger)rawP1Bpr
                                          plane1Width:(NSUInteger)p1W
                                         plane1Height:(NSUInteger)p1H
                                              is10Bit:(BOOL)is10Bit
                                            fullRange:(BOOL)fullRange
                                            ituMatrix:(uint32_t)ituMatrix
                                                 conn:(io_connect_t)conn
                                            ctxHandle:(uint32_t)ctxHandle;
- (A830TextureBacking *)a830AcquireRotatedBackingForKey:(uint64_t)key
                                              iosurface:(IOSurfaceRef)surface
                                                  plane:(NSUInteger)plane
                                               rotation:(NSUInteger)rotation
                                          nmPixelFormat:(uint16_t)nmFmt
                                           logicalWidth:(NSUInteger)logicalW
                                          logicalHeight:(NSUInteger)logicalH
                                            logicalBpr:(NSUInteger)logicalBpr
                                              physWidth:(NSUInteger)physW
                                             physHeight:(NSUInteger)physH
                                                physBpr:(NSUInteger)physBpr
                                            physPlaneOff:(uint64_t)physPlaneOff
                                                   conn:(io_connect_t)conn
                                              ctxHandle:(uint32_t)ctxHandle;
- (NSString *)name;
- (uint64_t)registryID;
- (const A830TargetDeviceArch *)targetDeviceInfo;
- (NSUInteger)featureProfile;
- (BOOL)hasUnifiedMemory;
- (BOOL)isLowPower;
- (BOOL)isHeadless;
- (BOOL)isRemovable;
- (BOOL)isDepth24Stencil8PixelFormatSupported;
- (BOOL)supportsMemorylessRenderTargets;
- (BOOL)supportsSampleCount:(NSUInteger)cnt;
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)cnt;
- (BOOL)supportPriorityBand;
- (uint64_t)singleFPConfig;
- (uint64_t)halfFPConfig;
- (uint64_t)doubleFPConfig;
- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)t pixelFormat:(MTLPixelFormat)f sampleCount:(NSUInteger)s;
- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)t pixelFormat:(MTLPixelFormat)f sampleCount:(NSUInteger)s sparsePageSize:(NSInteger)p;
- (id<MTLFence>)newFence;
- (id)newResourceGroupFromResources:(const id *)resources count:(NSUInteger)count;
- (id<MTLTexture>)newSharedTextureWithDescriptor:(MTLTextureDescriptor *)descriptor;
- (id<MTLBinaryArchive>)newBinaryArchiveWithDescriptor:(MTLBinaryArchiveDescriptor *)descriptor error:(NSError **)error;
- (id<MTLIndirectCommandBuffer>)newIndirectCommandBufferWithDescriptor:(MTLIndirectCommandBufferDescriptor *)d maxCommandCount:(NSUInteger)c options:(MTLResourceOptions)o;
- (id<MTLIndirectCommandBuffer>)newIndirectCommandBufferWithDescriptor:(MTLIndirectCommandBufferDescriptor *)d maxCount:(NSUInteger)c options:(MTLResourceOptions)o;
- (id)newIndirectComputeCommandEncoderWithBuffer:(id)b;
- (id)newIndirectRenderCommandEncoderWithBuffer:(id)b;
- (id)newIndirectArgumentBufferLayoutWithStructType:(id)t;
- (id)newVisibleFunctionTableWithDescriptor:(id)d;
- (id)newIntersectionFunctionTableWithDescriptor:(id)d;
- (id)newAccelerationStructureWithSize:(NSUInteger)size;
- (id)newAccelerationStructureWithSize:(NSUInteger)size resourceIndex:(NSUInteger)idx;
- (id)newAccelerationStructureWithSize:(NSUInteger)size withDescriptor:(id)d;
- (id)newAccelerationStructureWithBuffer:(id)b offset:(NSUInteger)off;
- (id)newAccelerationStructureWithBuffer:(id)b offset:(NSUInteger)off resourceIndex:(NSUInteger)idx;
- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithSize:(NSUInteger)size;
- (id)newTextureLayoutWithDescriptor:(MTLTextureDescriptor *)descriptor isHeapOrBufferBacked:(BOOL)backed;
- (id<MTLTexture>)newTextureWithBytesNoCopy:(void *)bytes length:(NSUInteger)length descriptor:(MTLTextureDescriptor *)descriptor deallocator:(void (^)(void *, NSUInteger))deallocator;
- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor error:(NSError **)error;
- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor destinationBinaryArchive:(id)archive error:(NSError **)error;
- (id<MTLLibrary>)newLibraryWithStitchedDescriptorSPI:(id)descriptor error:(NSError **)error;
- (void)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor completionHandler:(MTLNewLibraryCompletionHandler)completionHandler;
- (id<MTLLibrary>)newLibraryWithDAG:(NSString *)dag functions:(NSArray<id<MTLFunction>> *)functions error:(NSError **)error;
- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)descriptor;
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(MTLResourceOptions)options;
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)desc;
- (id<MTLEvent>)newEvent;
- (id<MTLSharedEvent>)newSharedEvent;
- (id<MTLSharedEvent>)newSharedEventWithHandle:(MTLSharedEventHandle *)handle;
- (MTLSize)maxThreadsPerThreadgroup;
- (NSUInteger)maxThreadgroupMemoryLength;
- (NSUInteger)maxBufferLength;
- (NSUInteger)maxBufferLengthInternal;
- (uint64_t)recommendedMaxWorkingSetSize;
- (NSUInteger)currentAllocatedSize;
- (NSUInteger)sharedMemorySize;
- (NSUInteger)dedicatedMemorySize;
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)fmt;
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)fmt;
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes;
- (NSUInteger)deviceLinearReadOnlyTextureAlignmentBytes;
- (BOOL)metalAssertionsEnabled;
- (void)setMetalAssertionsEnabled:(BOOL)v;
- (id<MTLCommandQueue>)newCommandQueue;
- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)count;
- (id<MTLCommandQueue>)newCommandQueueWithDescriptor:(MTLCommandQueueDescriptor *)desc;
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options;
- (id<MTLBuffer>)newBufferWithBytes:(const void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options;
- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options deallocator:(void (^)(void *, NSUInteger))deallocator;
- (id<MTLBuffer>)newBufferWithIOSurface:(IOSurfaceRef)surface;
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc;
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc iosurface:(IOSurfaceRef)iosurface plane:(NSUInteger)plane;
- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)desc;
- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)desc;
@end

@interface A830DirectMetalDevice (ComputePipeline)
- (id<MTLComputePipelineState>)a830NewComputePipelineWithFunction:(id<MTLFunction>)computeFunction
                                                  linkedFunctions:(id)linkedFunctions
                                                          options:(MTLPipelineOption)options
                                                       reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                            error:(NSError **)error;

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)fn
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                             error:(NSError **)error;

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)fn error:(NSError **)error;

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc
                                                             options:(MTLPipelineOption)options
                                                          reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                               error:(NSError **)error;

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc error:(NSError **)error;

- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)fn
                          completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler;

- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)fn
                                    options:(MTLPipelineOption)options
                          completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler;

- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc
                            completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler;

- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc
                                      options:(MTLPipelineOption)options
                            completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler;
@end

@interface A830DirectMetalDevice (RenderPipeline)
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection
                                                             error:(NSError **)error;

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc error:(NSError **)error;

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc
                           completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler;

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc
                                     options:(MTLPipelineOption)options
                           completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler;

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithMeshDescriptor:(id)desc
                                                               options:(MTLPipelineOption)options
                                                            reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection
                                                                 error:(NSError **)error;

- (void)newRenderPipelineStateWithMeshDescriptor:(id)desc
                                         options:(MTLPipelineOption)options
                               completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler;
@end
