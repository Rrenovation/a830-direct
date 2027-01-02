// SPDX-License-Identifier: MIT
// MTLFunctionStitchingGraph and MPSKernelDAG stitched library implementation.
#include "A830MetalCompileInternal.h"

@implementation A830DirectMetalStitchedFunction
+ (void)initialize {
    if (self == [A830DirectMetalStitchedFunction class]) {
        attachProtocolIfPresent(self, "MTLFunction");
    }
}
- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev
                         graph:(id)graph
                     functions:(NSArray *)functions
                        output:(id)output {
    self = [super init];
    if (!self) return nil;
    _device      = dev;
    _graph       = graph;
    _hasDagGraph = NO;
    _functions   = [functions copy];
    _output      = output;
    _name        = [[graph functionName] copy];
    return self;
}
- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev
                      dagGraph:(a830::A830MpsDagGraph)dagGraph
                     functions:(NSArray *)functions
                        output:(id)output {
    self = [super init];
    if (!self) return nil;
    _device      = dev;
    _graph       = nil;
    _dagGraph    = std::move(dagGraph);
    _hasDagGraph = YES;
    _functions   = [functions copy];
    _output      = output;
    _name        = a830SafeNSString(_dagGraph.name.c_str(), @"mps_dag");
    return self;
}
- (id<MTLDevice>)device {
    if (_device) return reinterpret_cast<id<MTLDevice>>(_device);
    return [_output respondsToSelector:@selector(device)] ? [_output device] : nil;
}
- (NSString *)name { return _name; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (NSDictionary *)functionConstantsDictionary { return @{}; }
- (NSUInteger)functionType {
    if (_hasDagGraph) return 5; // MTLFunctionTypeVisible
    Class spiCls = NSClassFromString(@"MTLFunctionStitchingGraphSPI");
    return (spiCls && [_graph isKindOfClass:spiCls]) ? 3 : 5;
}
- (id)forwardingTargetForSelector:(SEL)sel { (void)sel; return _output; }
- (BOOL)respondsToSelector:(SEL)sel {
    return sel == @selector(device) || sel == @selector(name) || sel == @selector(label) ||
           sel == @selector(setLabel:) || sel == @selector(functionType) ||
           sel == @selector(functionConstantsDictionary) ||
           [_output respondsToSelector:sel];
}
- (BOOL)isKindOfClass:(Class)cls { return cls == [self class] || [_output isKindOfClass:cls]; }
- (BOOL)conformsToProtocol:(Protocol *)p { return [_output conformsToProtocol:p]; }
@end

@implementation A830DirectMetalStitchedLibrary
+ (void)initialize {
    if (self == [A830DirectMetalStitchedLibrary class]) {
        attachProtocolIfPresent(self, "MTLLibrary");
    }
}
- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev functions:(NSArray *)functions {
    self = [super init];
    if (!self) return nil;
    _device    = dev;
    _functions = [functions copy];
    return self;
}
- (id<MTLDevice>)device { return reinterpret_cast<id<MTLDevice>>(_device); }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (NSInteger)type { return 0; }
- (NSString *)installName { return nil; }
- (NSArray<NSString *> *)functionNames { return [_functions valueForKey:@"name"]; }
- (id<MTLFunction>)newFunctionWithName:(NSString *)name {
    for (id fn in _functions) {
        if ([[fn name] isEqualToString:name]) return fn;
    }
    return nil;
}
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)desc error:(NSError **)error {
    id<MTLFunction> fn = [self newFunctionWithName:desc.name];
    if (!fn) {
        if (error) {
            *error = [NSError errorWithDomain:@"A830DirectMetal" code:1
                                     userInfo:@{NSLocalizedDescriptionKey: @"stitched function not found"}];
        }
        return nil;
    }
    if (desc.constantValues || (desc.specializedName && desc.specializedName.length > 0)) {
        std::vector<A830AirFuncConstValue> fcs;
        a830ResolveFuncConstants(fn, desc.constantValues, fcs, nullptr, nullptr, nullptr);
        NSString *eff = (desc.specializedName && desc.specializedName.length > 0) ? desc.specializedName : desc.name;
        if (!fcs.empty() || ![eff isEqualToString:fn.name]) {
            return reinterpret_cast<id<MTLFunction>>(
                [[A830DirectMetalSpecializedFunction alloc] initWithBaseFunction:fn
                                                                            name:eff
                                                                   funcConstants:std::move(fcs)
                                                               hasConstantValues:(desc.constantValues != nil)]);
        }
    }
    return fn;
}
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)desc
                          destinationArchive:(id)archive
                                       error:(NSError **)error {
    (void)archive;
    return [self newFunctionWithDescriptor:desc error:error];
}
- (id<MTLFunction>)newSpecializedFunctionWithDescriptorInternal:(MTLFunctionDescriptor *)desc
                                             destinationArchive:(id)archive
                                                  functionCache:(id)fnCache
                                                          error:(NSError **)error {
    (void)archive; (void)fnCache;
    return [self newFunctionWithDescriptor:desc error:error];
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)vals error:(NSError **)error {
    id<MTLFunction> fn = [self newFunctionWithName:name];
    if (!fn) {
        if (error) {
            *error = [NSError errorWithDomain:@"A830DirectMetal" code:1
                                     userInfo:@{NSLocalizedDescriptionKey: @"stitched function not found"}];
        }
        return nil;
    }
    if (vals) {
        std::vector<A830AirFuncConstValue> fcs;
        a830ResolveFuncConstants(fn, vals, fcs, nullptr, nullptr, nullptr);
        if (!fcs.empty()) {
            return reinterpret_cast<id<MTLFunction>>(
                [[A830DirectMetalSpecializedFunction alloc] initWithBaseFunction:fn
                                                                            name:name
                                                                   funcConstants:std::move(fcs)
                                                               hasConstantValues:YES]);
        }
    }
    return fn;
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name
                        constantValues:(MTLFunctionConstantValues *)vals
                         functionCache:(id)fnCache
                                 error:(NSError **)error {
    (void)fnCache;
    return [self newFunctionWithName:name constantValues:vals error:error];
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name
                        constantValues:(MTLFunctionConstantValues *)vals
                         functionCache:(id)fnCache
                       specializedName:(NSString *)specName
                                 error:(NSError **)error {
    (void)fnCache;
    if (specName && specName.length > 0) {
        MTLFunctionDescriptor *d = [MTLFunctionDescriptor new];
        d.name = name;
        d.specializedName = specName;
        d.constantValues = vals;
        return [self newFunctionWithDescriptor:d error:error];
    }
    return [self newFunctionWithName:name constantValues:vals error:error];
}
- (void)newFunctionWithName:(NSString *)name
             constantValues:(MTLFunctionConstantValues *)vals
          completionHandler:(void (^)(id<MTLFunction>, NSError *))handler {
    NSError *err = nil;
    id<MTLFunction> fn = [self newFunctionWithName:name constantValues:vals error:&err];
    if (handler) handler(fn, err);
}
- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)desc
                completionHandler:(void (^)(id<MTLFunction>, NSError *))handler {
    NSError *err = nil;
    id<MTLFunction> fn = [self newFunctionWithDescriptor:desc error:&err];
    if (handler) handler(fn, err);
}
@end

static bool a830AppendStitchGraph(A830DirectMetalStitchedFunction *sf, A830LinkedCompileStorage &st) {
    if (!sf || !sf->_name) return false;
    if (!sf->_hasDagGraph && !sf->_graph) return false;

    st.stitchKeep.emplace_back();
    A830StitchStorage &ss = st.stitchKeep.back();
    ss.symbolName = [sf->_name UTF8String];

    if (sf->_hasDagGraph) {
        const auto &dg = sf->_dagGraph;
        if (dg.nodes.empty()) {
            st.stitchKeep.pop_back();
            return false;
        }
        ss.outputNodeIndex = dg.outputNodeIndex;
        ss.calleeNames.reserve(dg.nodes.size());
        ss.nodeArgs.resize(dg.nodes.size());
        ss.nodes.resize(dg.nodes.size());
        for (size_t k = 0u; k < dg.nodes.size(); ++k) {
            const auto &dn = dg.nodes[k];
            ss.calleeNames.push_back(dn.calleeName);
            auto &avec = ss.nodeArgs[k];
            avec.reserve(dn.args.size());
            for (const auto &a : dn.args) {
                avec.push_back(A830AirStitchArg{ a.isInput ? 1u : 0u, a.index });
            }
            ss.nodes[k].callee_name = ss.calleeNames.back().c_str();
            ss.nodes[k].args        = avec.empty() ? nullptr : avec.data();
            ss.nodes[k].arg_count   = static_cast<uint32_t>(avec.size());
        }
    } else {
        id graph = sf->_graph;
        Class graphSpiCls = NSClassFromString(@"MTLFunctionStitchingGraphSPI");
        Class earlyRetCls = NSClassFromString(@"MTLFunctionStitchingEarlyReturnNode");
        Class inTexCls    = NSClassFromString(@"MTLFunctionStitchingInputTexture");
        Class inSmpCls    = NSClassFromString(@"MTLFunctionStitchingInputSampler");
        Class inBufCls    = NSClassFromString(@"MTLFunctionStitchingInputBufferAddress");
        Class inBufRawCls = NSClassFromString(@"MTLFunctionStitchingInputBuffer");
        Class inTidCls    = NSClassFromString(@"MTLFunctionStitchingBuiltinThreadPositionInGrid");
        const BOOL isKernelSpi = (graphSpiCls && [graph isKindOfClass:graphSpiCls]);

        NSMutableArray *list = [NSMutableArray array];
        NSArray *gnodes = [graph respondsToSelector:@selector(nodes)] ? [graph nodes] : nil;
        if (gnodes) [list addObjectsFromArray:gnodes];
        id outNode = [graph respondsToSelector:@selector(outputNode)] ? [graph outputNode] : nil;
        if (outNode && [list indexOfObjectIdenticalTo:outNode] == NSNotFound) {
            [list addObject:outNode];
        }
        if (list.count == 0) {
            st.stitchKeep.pop_back();
            return false;
        }
        if (isKernelSpi && outNode == nil) {
            ss.outputNodeIndex = UINT32_MAX;
        } else {
            ss.outputNodeIndex = outNode ? static_cast<uint32_t>([list indexOfObjectIdenticalTo:outNode])
                                         : static_cast<uint32_t>(list.count - 1);
        }
        ss.calleeNames.reserve(list.count);
        ss.nodeArgs.resize(list.count);
        ss.nodeDeps.resize(list.count);
        ss.nodes.resize(list.count);
        NSMutableArray *spiInputObjs = [NSMutableArray array];

        for (NSUInteger k = 0; k < list.count; ++k) {
            id node = list[k];
            const BOOL isEarly = (earlyRetCls && [node isKindOfClass:earlyRetCls]);
            NSArray *args = nil;
            if (isEarly) {
                id cond = [node respondsToSelector:@selector(condition)]
                              ? ((id (*)(id, SEL))objc_msgSend)(node, @selector(condition)) : nil;
                if (!cond) {
                    st.stitchKeep.pop_back();
                    return false;
                }
                ss.calleeNames.emplace_back();
                args = @[cond];
            } else {
                NSString *cname = [node respondsToSelector:@selector(name)] ? [node name] : nil;
                if (!cname || cname.length == 0) {
                    st.stitchKeep.pop_back();
                    return false;
                }
                ss.calleeNames.emplace_back([cname UTF8String]);
                args = [node respondsToSelector:@selector(arguments)] ? [node arguments] : nil;
            }
            auto &avec = ss.nodeArgs[k];
            avec.reserve(args ? args.count : 0);
            for (id arg in args) {
                NSUInteger at = [list indexOfObjectIdenticalTo:arg];
                if (at != NSNotFound) {
                    avec.push_back(A830AirStitchArg{ 0u, static_cast<uint32_t>(at) });
                } else if (!isKernelSpi && [arg respondsToSelector:@selector(argumentIndex)]) {
                    const NSUInteger idx = ((NSUInteger (*)(id, SEL))objc_msgSend)(arg, @selector(argumentIndex));
                    avec.push_back(A830AirStitchArg{ 1u, static_cast<uint32_t>(idx) });
                } else if (isKernelSpi && !isEarly) {
                    NSUInteger idx = [spiInputObjs indexOfObjectIdenticalTo:arg];
                    if (idx == NSNotFound) {
                        A830AirStitchInput inp{};
                        if (inTexCls && [arg isKindOfClass:inTexCls]) {
                            inp.kind = A830_AIR_STITCH_INPUT_TEXTURE;
                        } else if (inSmpCls && [arg isKindOfClass:inSmpCls]) {
                            inp.kind = A830_AIR_STITCH_INPUT_SAMPLER;
                        } else if ((inBufCls && [arg isKindOfClass:inBufCls]) ||
                                   (inBufRawCls && [arg isKindOfClass:inBufRawCls])) {
                            inp.kind = A830_AIR_STITCH_INPUT_BUFFER_ADDRESS;
                            if ([arg respondsToSelector:sel_getUid("byteOffset")]) {
                                inp.byte_offset = ((NSUInteger (*)(id, SEL))objc_msgSend)(arg, sel_getUid("byteOffset"));
                            }
                            if ([arg respondsToSelector:sel_getUid("dereference")]) {
                                inp.dereference = ((BOOL (*)(id, SEL))objc_msgSend)(arg, sel_getUid("dereference")) ? 1u : 0u;
                            }
                        } else if (inTidCls && [arg isKindOfClass:inTidCls]) {
                            inp.kind = A830_AIR_STITCH_INPUT_THREAD_POSITION;
                        } else if ([arg respondsToSelector:@selector(argumentIndex)]) {
                            // Fallback for mixed input nodes if any
                            const NSUInteger aidx = ((NSUInteger (*)(id, SEL))objc_msgSend)(arg, @selector(argumentIndex));
                            avec.push_back(A830AirStitchArg{ 1u, static_cast<uint32_t>(aidx) });
                            continue;
                        } else {
                            st.stitchKeep.pop_back();
                            return false;
                        }
                        if (inp.kind != A830_AIR_STITCH_INPUT_THREAD_POSITION) {
                            inp.binding = static_cast<uint32_t>(((NSUInteger (*)(id, SEL))objc_msgSend)(arg, sel_getUid("bindIndex")));
                        }
                        idx = spiInputObjs.count;
                        [spiInputObjs addObject:arg];
                        ss.inputs.push_back(inp);
                    }
                    avec.push_back(A830AirStitchArg{ 1u, static_cast<uint32_t>(idx) });
                } else {
                    st.stitchKeep.pop_back();
                    return false;
                }
            }
            NSArray *after = [node respondsToSelector:@selector(controlDependencies)]
                                 ? [node controlDependencies] : nil;
            auto &dvec = ss.nodeDeps[k];
            if (after && after.count > 0) {
                dvec.reserve(after.count);
                for (id dep in after) {
                    NSUInteger dat = [list indexOfObjectIdenticalTo:dep];
                    if (dat == NSNotFound || dat >= list.count) {
                        st.stitchKeep.pop_back();
                        return false;
                    }
                    dvec.push_back(static_cast<uint32_t>(dat));
                }
            }
            ss.nodes[k] = A830AirStitchNode{};
            ss.nodes[k].callee_name       = isEarly ? nullptr : ss.calleeNames.back().c_str();
            ss.nodes[k].args              = avec.empty() ? nullptr : avec.data();
            ss.nodes[k].arg_count         = static_cast<uint32_t>(avec.size());
            ss.nodes[k].is_early_return   = isEarly ? 1u : 0u;
            ss.nodes[k].control_deps      = dvec.empty() ? nullptr : dvec.data();
            ss.nodes[k].control_dep_count = static_cast<uint32_t>(dvec.size());
        }
    }

    if (sf->_functions) {
        ss.fnBitcodes.reserve(sf->_functions.count);
        ss.fns.reserve(sf->_functions.count);
        for (id fn in sf->_functions) {
            if ([fn isMemberOfClass:[A830DirectMetalStitchedFunction class]]) {
                a830AppendStitchGraph(reinterpret_cast<A830DirectMetalStitchedFunction *>(fn), st);
                continue;
            }
            NSData *bc = nil;
            std::string entryName, pubName;
            const A830AirFuncConstValue *fcs = nullptr;
            uint32_t fcCount = 0u;
            a830ExtractFunctionCompileInputs(fn, &bc, entryName, pubName, &fcs, &fcCount);
            if (!bc || bc.length < 4 || pubName.empty()) continue;
            ss.fnNames.push_back(std::move(pubName));
            ss.fnEntryNames.push_back(entryName.empty() ? ss.fnNames.back() : std::move(entryName));
            ss.fnBitcodes.push_back(bc);
            A830AirLinkedFunction lf{};
            lf.symbol_name   = ss.fnNames.back().c_str();
            lf.bitcode_bytes = reinterpret_cast<const uint8_t *>(bc.bytes);
            lf.bitcode_size  = bc.length;
            lf.entry_name    = ss.fnEntryNames.back().c_str();
            if (fcs && fcCount > 0u) {
                ss.fnFcs.emplace_back(fcs, fcs + fcCount);
                lf.func_constants      = ss.fnFcs.back().data();
                lf.func_constant_count = fcCount;
            }
            ss.fns.push_back(lf);
        }
    }
    A830AirStitchGraph sg{};
    sg.symbol_name       = ss.symbolName.c_str();
    sg.nodes             = ss.nodes.data();
    sg.node_count        = static_cast<uint32_t>(ss.nodes.size());
    sg.output_node_index = ss.outputNodeIndex;
    sg.functions         = ss.fns.empty() ? nullptr : ss.fns.data();
    sg.function_count    = static_cast<uint32_t>(ss.fns.size());
    sg.inputs            = ss.inputs.empty() ? nullptr : ss.inputs.data();
    sg.input_count       = static_cast<uint32_t>(ss.inputs.size());
    st.stitched.push_back(sg);
    return true;
}

A830_INTERNAL void a830PopulateLinkedAndStitched(id linkedObj, id<MTLFunction> entryFn,
                                          A830LinkedCompileStorage &st, A830AirCompileRequest &req) {
    if (entryFn && [entryFn isMemberOfClass:[A830DirectMetalStitchedFunction class]]) {
        if (!a830AppendStitchGraph(reinterpret_cast<A830DirectMetalStitchedFunction *>(entryFn), st)) {
            A830DirectMetalStitchedFunction *sf = reinterpret_cast<A830DirectMetalStitchedFunction *>(entryFn);
            a830LogDiag("[A830DirectMetal] WARN: a830AppendStitchGraph failed for %s\n",
                        sf->_name ? sf->_name.UTF8String : "?");
        }
    }
    if (linkedObj) {
        NSMutableArray *all = [NSMutableArray array];
        if ([linkedObj respondsToSelector:@selector(functions)]) {
            NSArray *a = [linkedObj functions];
            if (a) [all addObjectsFromArray:a];
        }
        if ([linkedObj respondsToSelector:@selector(privateFunctions)]) {
            NSArray *a = [linkedObj privateFunctions];
            if (a) [all addObjectsFromArray:a];
        }
        if ([linkedObj respondsToSelector:@selector(binaryFunctions)]) {
            NSArray *a = [linkedObj binaryFunctions];
            if (a) [all addObjectsFromArray:a];
        }
        if ([linkedObj respondsToSelector:@selector(groups)]) {
            NSDictionary *g = [linkedObj groups];
            for (id k in g) {
                NSArray *a = g[k];
                if ([a isKindOfClass:[NSArray class]]) [all addObjectsFromArray:a];
            }
        }
        for (id fn in all) {
            if ([fn isMemberOfClass:[A830DirectMetalStitchedFunction class]]) {
                A830DirectMetalStitchedFunction *sf = reinterpret_cast<A830DirectMetalStitchedFunction *>(fn);
                if (a830AppendStitchGraph(sf, st)) {
                    st.linkedNames.emplace_back([sf->_name UTF8String]);
                    A830AirLinkedFunction lf{};
                    lf.symbol_name = st.linkedNames.back().c_str();
                    lf.entry_name  = lf.symbol_name;
                    st.linked.push_back(lf);
                }
                continue;
            }
            NSData *bc = nil;
            std::string entryName, pubName;
            const A830AirFuncConstValue *fcs = nullptr;
            uint32_t fcCount = 0u;
            a830ExtractFunctionCompileInputs(fn, &bc, entryName, pubName, &fcs, &fcCount);
            if (!bc || bc.length < 4 || pubName.empty()) continue;
            st.linkedNames.push_back(std::move(pubName));
            st.linkedEntryNames.push_back(entryName.empty() ? st.linkedNames.back() : std::move(entryName));
            st.linkedBitcodes.push_back(bc);
            A830AirLinkedFunction lf{};
            lf.symbol_name   = st.linkedNames.back().c_str();
            lf.bitcode_bytes = reinterpret_cast<const uint8_t *>(bc.bytes);
            lf.bitcode_size  = bc.length;
            lf.entry_name    = st.linkedEntryNames.back().c_str();
            if (fcs && fcCount > 0u) {
                st.linkedFcs.emplace_back(fcs, fcs + fcCount);
                lf.func_constants      = st.linkedFcs.back().data();
                lf.func_constant_count = fcCount;
            }
            st.linked.push_back(lf);
        }
    }
    if (!st.linked.empty()) {
        req.linked_functions      = st.linked.data();
        req.linked_function_count = static_cast<uint32_t>(st.linked.size());
    }
    if (!st.stitched.empty()) {
        req.stitched_functions      = st.stitched.data();
        req.stitched_function_count = static_cast<uint32_t>(st.stitched.size());
    }
}
