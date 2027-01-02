// SPDX-License-Identifier: MIT
// Cold-path AIR compilation, function specialization, stitching & reflection internals.
#pragma once

#include <deque>

#include "A830MetalDeviceClass.h"
#include "air_to_nir/air_to_nir_cabi.h"
#include "a830_func_constants.hpp"
#include "a830_mps_dag.hpp"

@interface A830DirectMetalSpecializedFunction : NSObject {
@public
    id                               _baseFunction;
    NSString                        *_name;
    NSString                        *_entryName;
    NSString                        *_label;
    std::vector<A830AirFuncConstValue> _funcConstants;
    BOOL                             _hasConstantValues;
}
- (instancetype)initWithBaseFunction:(id)base
                                name:(NSString *)name
                       funcConstants:(std::vector<A830AirFuncConstValue>)fcs
                   hasConstantValues:(BOOL)hasVals;
- (NSString *)name;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
- (NSData *)bitcodeData;
- (id)forwardingTargetForSelector:(SEL)sel;
- (BOOL)respondsToSelector:(SEL)sel;
- (BOOL)isKindOfClass:(Class)cls;
- (BOOL)conformsToProtocol:(Protocol *)p;
@end

@interface A830DirectMetalStitchedFunction : NSObject {
@public
    __weak A830DirectMetalDevice *_device;
    id                            _graph;
    a830::A830MpsDagGraph         _dagGraph;
    BOOL                          _hasDagGraph;
    NSArray                      *_functions;
    id                            _output;
    NSString                     *_name;
    NSString                     *_label;
}
- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev
                         graph:(id)graph
                     functions:(NSArray *)functions
                        output:(id)output;
- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev
                      dagGraph:(a830::A830MpsDagGraph)dagGraph
                     functions:(NSArray *)functions
                        output:(id)output;
- (id<MTLDevice>)device;
- (NSString *)name;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
- (NSDictionary *)functionConstantsDictionary;
- (NSUInteger)functionType;
- (id)forwardingTargetForSelector:(SEL)sel;
- (BOOL)respondsToSelector:(SEL)sel;
- (BOOL)isKindOfClass:(Class)cls;
- (BOOL)conformsToProtocol:(Protocol *)p;
@end

@interface A830DirectMetalStitchedLibrary : NSObject {
@public
    __weak A830DirectMetalDevice *_device;
    NSArray  *_functions;
    NSString *_label;
}
- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev functions:(NSArray *)functions;
- (id<MTLDevice>)device;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
- (NSInteger)type;
- (NSString *)installName;
- (NSArray<NSString *> *)functionNames;
- (id<MTLFunction>)newFunctionWithName:(NSString *)name;
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)desc error:(NSError **)error;
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)desc destinationArchive:(id)archive error:(NSError **)error;
- (id<MTLFunction>)newSpecializedFunctionWithDescriptorInternal:(MTLFunctionDescriptor *)desc destinationArchive:(id)archive functionCache:(id)fnCache error:(NSError **)error;
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)vals error:(NSError **)error;
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)vals functionCache:(id)fnCache error:(NSError **)error;
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)vals functionCache:(id)fnCache specializedName:(NSString *)specName error:(NSError **)error;
- (void)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)vals completionHandler:(void (^)(id<MTLFunction>, NSError *))handler;
- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)desc completionHandler:(void (^)(id<MTLFunction>, NSError *))handler;
@end

@interface A830DirectMetalComputeReflection : MTLComputePipelineReflection {
    NSArray *_bindings;
}
- (instancetype)initWithBindings:(NSArray *)bindings;
- (NSArray *)bindings;
- (NSArray *)arguments;
@end

@interface A830DirectMetalRenderReflection : MTLRenderPipelineReflection {
    NSArray *_vertexBindings;
    NSArray *_fragmentBindings;
}
- (instancetype)initWithVertexBindings:(NSArray *)vb fragmentBindings:(NSArray *)fb;
- (NSArray *)vertexBindings;
- (NSArray *)vertexArguments;
- (NSArray *)fragmentBindings;
- (NSArray *)fragmentArguments;
@end

struct A830StitchStorage {
    std::string                      symbolName;
    std::vector<std::string>         calleeNames;
    std::vector<std::vector<A830AirStitchArg>> nodeArgs;
    std::vector<std::vector<uint32_t>> nodeDeps;
    std::vector<A830AirStitchNode>     nodes;
    std::vector<A830AirStitchInput>    inputs;
    std::deque<std::string>          fnNames;
    std::deque<std::string>          fnEntryNames;
    std::vector<NSData *>            fnBitcodes;
    std::deque<std::vector<A830AirFuncConstValue>> fnFcs;
    std::vector<A830AirLinkedFunction> fns;
    uint32_t                         outputNodeIndex = 0u;
};

struct A830LinkedCompileStorage {
    std::deque<std::string>          linkedNames;
    std::deque<std::string>          linkedEntryNames;
    std::vector<NSData *>            linkedBitcodes;
    std::deque<std::vector<A830AirFuncConstValue>> linkedFcs;
    std::vector<A830AirLinkedFunction> linked;
    std::deque<A830StitchStorage>    stitchKeep;
    std::vector<A830AirStitchGraph>    stitched;
};

// Function constant & specialization interfaces (defined in A830MetalFunctionSpecialization.mm).
A830_INTERNAL void a830ExtractFunctionCompileInputs(id fn,
                                                     NSData * __strong *outBitcode,
                                                     std::string &outEntryName,
                                                     std::string &outPublicName,
                                                     const A830AirFuncConstValue **outFcs,
                                                     uint32_t *outFcCount);
A830_INTERNAL void a830ResolveFuncConstants(id baseFn,
                                             id constantValues,
                                             std::vector<A830AirFuncConstValue> &outFcs,
                                             bool *outMissingRequired,
                                             std::string *outMissingName,
                                             bool *outUnexpectedSerialized);
A830_INTERNAL void a830InstallSpecializationHooks(void);

// Stitching / linked-function assembly (defined in A830MetalStitching.mm).
A830_INTERNAL void a830PopulateLinkedAndStitched(id linkedObj, id<MTLFunction> entryFn,
                                                 A830LinkedCompileStorage &st, A830AirCompileRequest &req);

// AIR compiler pool / MetalPackStore cold bridge (implemented in A830MetalPipelines.mm).
// MetalPackStore handles and the negative compile cache stay private to that TU.
A830_INTERNAL bool a830AirPoolCreateCb(uint32_t chipId, A830AirCompiler **outCompiler, void *ctx);
A830_INTERNAL void a830AirPoolDestroyCb(A830AirCompiler *compiler, void *ctx);
A830_INTERNAL dispatch_queue_t a830AirCompileQueue(void);
A830_INTERNAL void a830GetInitialAirCacheInfo(std::string &outDir, const char **outModeName);
A830_INTERNAL A830AirStatus a830CompileAirPooled(A830DirectMetalDevice *dev,
                                               const A830AirCompileRequest *req,
                                               A830AirCompiledShader *outShader,
                                               int *outCacheHit);
