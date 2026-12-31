// SPDX-License-Identifier: MIT
// Private iOS 26 Metal.framework base class & SPI category declarations.
#pragma once

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurfaceRef.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <mach/mach.h>
#import <mach/mach_time.h>

typedef struct A830TargetDeviceArch {
    uint64_t    target;
    uint32_t    version;
    const char *name;
} A830TargetDeviceArch;

@interface _MTLObjectWithLabel : NSObject
@property (copy, atomic) NSString *label;
@end

@interface _MTLDevice : NSObject
- (instancetype)init;
@end

@interface _MTLResource : _MTLObjectWithLabel
@end

@interface _MTLCommandQueue : _MTLObjectWithLabel
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLCommandQueueDescriptor *)descriptor;
- (instancetype)initWithDevice:(id<MTLDevice>)device maxCommandBufferCount:(NSUInteger)count;
@end

@interface _MTLCommandBuffer : _MTLObjectWithLabel
- (instancetype)initWithQueue:(id<MTLCommandQueue>)queue
           retainedReferences:(BOOL)retainedReferences
         synchronousDebugMode:(BOOL)synchronousDebugMode;
@end

@interface _MTLCommandEncoder : _MTLObjectWithLabel
- (instancetype)initWithCommandBuffer:(id<MTLCommandBuffer>)commandBuffer;
- (void)endEncoding;
@end

@interface _MTLComputePipelineState : NSObject
- (instancetype)initWithDevice:(id<MTLDevice>)device pipelineStateDescriptor:(MTLComputePipelineDescriptor *)desc;
@end

@interface _MTLRenderPipelineState : NSObject
- (instancetype)initWithDevice:(id<MTLDevice>)device pipelineStateDescriptor:(MTLRenderPipelineDescriptor *)desc;
@end

@interface _MTLSamplerState : NSObject
- (instancetype)initWithDevice:(id<MTLDevice>)device samplerDescriptor:(MTLSamplerDescriptor *)desc;
@end

@interface _MTLDepthStencilState : NSObject
- (instancetype)initWithDevice:(id<MTLDevice>)device depthStencilDescriptor:(MTLDepthStencilDescriptor *)desc;
@end

@interface NSObject (A830PrivateMTLFunctionSPI)
- (NSData *)bitcodeData;
- (BOOL)applyFunctionConstants;
- (const void *)constantValueWithFunctionConstant:(id)fc;
- (void *)serializedConstantDataForFunction:(id)function
                                   dataSize:(NSUInteger *)size
                               errorMessage:(NSString **)error;
@end

@interface NSObject (A830MetalReflectionSPI)
- (id)initWithName:(NSString *)name access:(NSUInteger)access isActive:(BOOL)active
     locationIndex:(NSUInteger)index arraySize:(NSUInteger)length
          dataType:(NSUInteger)type textureType:(NSUInteger)textureType
    isDepthTexture:(BOOL)depth;
- (id)initWithName:(NSString *)name type:(NSUInteger)type access:(NSUInteger)access
          isActive:(BOOL)active locationIndex:(NSUInteger)index
         arraySize:(NSUInteger)length dataType:(NSUInteger)dataType
       pixelFormat:(NSUInteger)format aluType:(NSUInteger)aluType
  isConstantBuffer:(BOOL)constant dataSize:(NSUInteger)size alignment:(NSUInteger)alignment;
- (id)initWithName:(NSString *)name type:(NSUInteger)type access:(NSUInteger)access
          isActive:(BOOL)active locationIndex:(NSUInteger)index
         arraySize:(NSUInteger)length dataType:(NSUInteger)dataType
          dataSize:(NSUInteger)size alignment:(NSUInteger)alignment;
- (id)initWithName:(NSString *)name type:(NSUInteger)type access:(NSUInteger)access
             index:(NSUInteger)index active:(BOOL)active arrayLength:(NSUInteger)length;
- (void)setIsArgument:(BOOL)isArgument;
@end
