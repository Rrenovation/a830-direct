// SPDX-License-Identifier: MIT
// MTLFunctionConstantValues / _MTLLibrary specialization hooks and proxy function.
#include "A830MetalCompileInternal.h"
#include <os/lock.h>

static char kA830FcBoxAssocKey = 0;

@interface A830FuncConstBox : NSObject {
@public
    std::mutex            _lock;
    a830::A830FuncConstMap _map;
}
- (A830FuncConstBox *)a830Clone;
@end

@implementation A830FuncConstBox
- (A830FuncConstBox *)a830Clone {
    A830FuncConstBox *cp = [A830FuncConstBox new];
    std::lock_guard<std::mutex> g(_lock);
    cp->_map = _map;
    return cp;
}
@end

static A830FuncConstBox *a830GetOrCreateFcBox(id obj, bool createIfMissing) {
    if (!obj) return nil;
    A830FuncConstBox *box = objc_getAssociatedObject(obj, &kA830FcBoxAssocKey);
    if (!box && createIfMissing) {
        static os_unfair_lock sAssocLock = OS_UNFAIR_LOCK_INIT;
        os_unfair_lock_lock(&sAssocLock);
        box = objc_getAssociatedObject(obj, &kA830FcBoxAssocKey);
        if (!box) {
            box = [A830FuncConstBox new];
            objc_setAssociatedObject(obj, &kA830FcBoxAssocKey, box, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        os_unfair_lock_unlock(&sAssocLock);
    }
    return box;
}

@implementation A830DirectMetalSpecializedFunction
+ (void)initialize {
    if (self == [A830DirectMetalSpecializedFunction class]) {
        attachProtocolIfPresent(self, "MTLFunction");
    }
}
- (instancetype)initWithBaseFunction:(id)base
                                name:(NSString *)name
                       funcConstants:(std::vector<A830AirFuncConstValue>)fcs
                   hasConstantValues:(BOOL)hasVals {
    self = [super init];
    if (!self) return nil;
    _baseFunction      = base;
    _entryName         = ([base respondsToSelector:@selector(name)] && [base name])
                             ? [[base name] copy]
                             : (name ? [name copy] : @"");
    _name              = (name && name.length > 0) ? [name copy] : [_entryName copy];
    _funcConstants     = std::move(fcs);
    _hasConstantValues = hasVals;
    return self;
}
- (NSString *)name { return _name; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (NSData *)bitcodeData {
    return [_baseFunction respondsToSelector:@selector(bitcodeData)] ? [_baseFunction bitcodeData] : nil;
}
- (id)forwardingTargetForSelector:(SEL)sel { (void)sel; return _baseFunction; }
- (BOOL)respondsToSelector:(SEL)sel {
    return sel == @selector(name) || sel == @selector(label) || sel == @selector(setLabel:) ||
           sel == @selector(bitcodeData) || [_baseFunction respondsToSelector:sel];
}
- (BOOL)isKindOfClass:(Class)cls { return cls == [self class] || [_baseFunction isKindOfClass:cls]; }
- (BOOL)conformsToProtocol:(Protocol *)p { return [_baseFunction conformsToProtocol:p]; }
@end

A830_INTERNAL void a830ExtractFunctionCompileInputs(id fn,
                                             NSData * __strong *outBitcode,
                                             std::string &outEntryName,
                                             std::string &outPublicName,
                                             const A830AirFuncConstValue **outFcs,
                                             uint32_t *outFcCount) {
    if (outBitcode) *outBitcode = nil;
    outEntryName.clear();
    outPublicName.clear();
    if (outFcs) *outFcs = nullptr;
    if (outFcCount) *outFcCount = 0u;
    if (!fn) return;

    if ([fn isKindOfClass:[A830DirectMetalSpecializedFunction class]]) {
        A830DirectMetalSpecializedFunction *sf = reinterpret_cast<A830DirectMetalSpecializedFunction *>(fn);
        if (outBitcode) *outBitcode = [sf bitcodeData];
        if (sf->_entryName) outEntryName = [sf->_entryName UTF8String];
        if (sf->_name) outPublicName = [sf->_name UTF8String];
        if (!sf->_funcConstants.empty()) {
            if (outFcs) *outFcs = sf->_funcConstants.data();
            if (outFcCount) *outFcCount = static_cast<uint32_t>(sf->_funcConstants.size());
        }
        return;
    }
    if (outBitcode && [fn respondsToSelector:@selector(bitcodeData)]) {
        *outBitcode = [fn bitcodeData];
    }
    NSString *nm = [fn respondsToSelector:@selector(name)] ? [fn name] : nil;
    if (nm) {
        outEntryName = [nm UTF8String];
        outPublicName = outEntryName;
    }
}

A830_INTERNAL void a830ResolveFuncConstants(id baseFn,
                                     id constantValues,
                                     std::vector<A830AirFuncConstValue> &outFcs,
                                     bool *outMissingRequired,
                                     std::string *outMissingName,
                                     bool *outUnexpectedSerialized) {
    outFcs.clear();
    if (outMissingRequired) *outMissingRequired = false;
    if (outMissingName) outMissingName->clear();
    if (outUnexpectedSerialized) *outUnexpectedSerialized = false;

    NSDictionary *declDict = (baseFn && [baseFn respondsToSelector:@selector(functionConstantsDictionary)])
                                 ? [baseFn functionConstantsDictionary]
                                 : nil;
    std::unordered_map<std::string, uint32_t> nameToIndex;
    if ([declDict isKindOfClass:[NSDictionary class]]) {
        for (id key in declDict) {
            id fcObj = declDict[key];
            if (![key isKindOfClass:[NSString class]] || !fcObj) continue;
            if ([fcObj respondsToSelector:@selector(index)]) {
                const NSUInteger idx = ((NSUInteger (*)(id, SEL))objc_msgSend)(fcObj, @selector(index));
                nameToIndex[[static_cast<NSString *>(key) UTF8String]] = static_cast<uint32_t>(idx);
            }
        }
    }

    if (constantValues) {
        // 1. Primary authoritative path: query Apple's own MTLFunctionConstantValuesInternal
        //    reader for every declared MTLFunctionConstant so values set before bundle +load
        //    or via any private Apple API are never missed.
        std::unordered_map<uint32_t, A830AirFuncConstValue> merged;
        if ([declDict isKindOfClass:[NSDictionary class]] &&
            [constantValues respondsToSelector:@selector(constantValueWithFunctionConstant:)]) {
            for (id key in declDict) {
                id fcObj = declDict[key];
                if (!fcObj || ![fcObj respondsToSelector:@selector(index)] ||
                    ![fcObj respondsToSelector:@selector(type)]) {
                    continue;
                }
                const void *valPtr = [constantValues constantValueWithFunctionConstant:fcObj];
                if (!valPtr) continue;
                const uint32_t idx = static_cast<uint32_t>(
                    ((NSUInteger (*)(id, SEL))objc_msgSend)(fcObj, @selector(index)));
                const uint64_t mtlType = static_cast<uint64_t>(
                    ((NSUInteger (*)(id, SEL))objc_msgSend)(fcObj, @selector(type)));
                uint32_t nmType = 0u, packed = 0u, stride = 0u;
                if (a830::mtlDataTypeToNmAirFc(mtlType, &nmType, &packed, &stride)) {
                    A830AirFuncConstValue v{};
                    v.index = idx;
                    v.type  = nmType;
                    v.size  = packed;
                    std::memcpy(v.data, valPtr, packed);
                    merged[idx] = v;
                }
            }
        }
        // 2. Merge any extra bindings captured by our setter hooks (e.g. undeclared indices).
        A830FuncConstBox *box = a830GetOrCreateFcBox(constantValues, false);
        if (box) {
            std::vector<A830AirFuncConstValue> boxFcs;
            {
                std::lock_guard<std::mutex> g(box->_lock);
                box->_map.resolve(nameToIndex, boxFcs);
            }
            for (const auto &v : boxFcs) {
                if (merged.find(v.index) == merged.end()) {
                    merged[v.index] = v;
                }
            }
        }
        outFcs.reserve(merged.size());
        for (const auto &[idx, val] : merged) {
            (void)idx;
            outFcs.push_back(val);
        }
        std::sort(outFcs.begin(), outFcs.end(),
                  [](const A830AirFuncConstValue &a, const A830AirFuncConstValue &b) {
                      return a.index < b.index;
                  });
        // Detect if constantValues still carries serialized entries not resolved above.
        if (outFcs.empty() && [declDict isKindOfClass:[NSDictionary class]] && declDict.count > 0 &&
            [constantValues respondsToSelector:@selector(serializedConstantDataForFunction:dataSize:errorMessage:)]) {
            NSUInteger serSize = 0u;
            NSString *serErr = nil;
            void *serPtr = [constantValues serializedConstantDataForFunction:baseFn
                                                                    dataSize:&serSize
                                                                errorMessage:&serErr];
            if (serPtr) {
                if (serSize > 4u) {
                    if (outUnexpectedSerialized) *outUnexpectedSerialized = true;
                    const auto *b = static_cast<const uint8_t *>(serPtr);
                    char hex[65]{};
                    const size_t show = (serSize < 24u) ? serSize : 24u;
                    for (size_t i = 0u; i < show; ++i) {
                        std::snprintf(hex + i * 2u, 3u, "%02x", b[i]);
                    }
                    NSString *bn = [baseFn respondsToSelector:@selector(name)] ? [baseFn name] : @"?";
                    a830LogDiagOnce("[A830DirectMetal] FC box empty but serialized=%lu fn=%s hex=%s",
                                static_cast<unsigned long>(serSize),
                                bn ? [bn UTF8String] : "?", hex);
                }
                std::free(serPtr);
            }
        }
    }

    if ([declDict isKindOfClass:[NSDictionary class]]) {
        for (id key in declDict) {
            id fcObj = declDict[key];
            if (!fcObj || ![fcObj respondsToSelector:@selector(required)] ||
                ![fcObj respondsToSelector:@selector(index)]) {
                continue;
            }
            const BOOL reqd = ((BOOL (*)(id, SEL))objc_msgSend)(fcObj, @selector(required));
            if (!reqd) continue;
            const uint32_t idx = static_cast<uint32_t>(
                ((NSUInteger (*)(id, SEL))objc_msgSend)(fcObj, @selector(index)));
            bool found = false;
            for (const auto &v : outFcs) {
                if (v.index == idx) { found = true; break; }
            }
            if (!found) {
                if (outMissingRequired) *outMissingRequired = true;
                if (outMissingName && [key isKindOfClass:[NSString class]]) {
                    *outMissingName = [static_cast<NSString *>(key) UTF8String];
                }
                break;
            }
        }
    }
}

namespace {

using A830FcSetIdxIMP   = void (*)(id, SEL, const void *, MTLDataType, NSUInteger);
using A830FcSetRangeIMP = void (*)(id, SEL, const void *, MTLDataType, NSRange);
using A830FcSetNameIMP  = void (*)(id, SEL, const void *, MTLDataType, NSString *);
using A830FcResetIMP    = void (*)(id, SEL);
using A830CopyZoneIMP   = void *(*)(id, SEL, NSZone *);

using A830LibNewFnNameIMP           = void *(*)(id, SEL, NSString *);
using A830LibNewFnConstErrIMP       = void *(*)(id, SEL, NSString *, id, NSError * __autoreleasing *);
using A830LibNewFnConstPlErrIMP     = void *(*)(id, SEL, NSString *, id, id, NSError * __autoreleasing *);
using A830LibNewFnConstFcSpecErrIMP = void *(*)(id, SEL, NSString *, id, id, NSString *, NSError * __autoreleasing *);
using A830LibNewFnDescErrIMP        = void *(*)(id, SEL, id, NSError * __autoreleasing *);
using A830LibNewFnDescArchErrIMP    = void *(*)(id, SEL, id, id, NSError * __autoreleasing *);
using A830LibNewFnDescIntErrIMP     = void *(*)(id, SEL, id, id, id, NSError * __autoreleasing *);
using A830LibNewFnConstAsyncIMP     = void (*)(id, SEL, NSString *, id, void (^)(id<MTLFunction>, NSError *));
using A830LibNewFnConstPlAsyncIMP   = void (*)(id, SEL, NSString *, id, id, void (^)(id<MTLFunction>, NSError *));
using A830LibNewFnConstFcSpecAsyncIMP = void (*)(id, SEL, NSString *, id, id, NSString *, void (^)(id<MTLFunction>, NSError *));
using A830LibNewFnDescAsyncIMP      = void (*)(id, SEL, id, void (^)(id<MTLFunction>, NSError *));
using A830LibNewFnDescArchFcAsyncIMP = void (*)(id, SEL, id, id, id, void (^)(id<MTLFunction>, NSError *));

A830FcSetIdxIMP   sOrigFcSetIdx   = nullptr;
A830FcSetRangeIMP sOrigFcSetRange = nullptr;
A830FcSetNameIMP  sOrigFcSetName  = nullptr;
A830FcResetIMP    sOrigFcReset    = nullptr;
A830CopyZoneIMP   sOrigFcCopyZone = nullptr;

A830LibNewFnNameIMP             sOrigLibNewFnName             = nullptr;
A830LibNewFnConstErrIMP         sOrigLibNewFnConstErr         = nullptr;
A830LibNewFnConstPlErrIMP       sOrigLibNewFnConstPlErr       = nullptr;
A830LibNewFnConstPlErrIMP       sOrigLibNewFnConstFcErr       = nullptr;
A830LibNewFnConstFcSpecErrIMP   sOrigLibNewFnConstFcSpecErr   = nullptr;
A830LibNewFnDescErrIMP          sOrigLibNewFnDescErr          = nullptr;
A830LibNewFnDescArchErrIMP      sOrigLibNewFnDescArchErr      = nullptr;
A830LibNewFnDescIntErrIMP       sOrigLibNewFnDescIntErr       = nullptr;
A830LibNewFnConstAsyncIMP       sOrigLibNewFnConstAsync       = nullptr;
A830LibNewFnConstPlAsyncIMP     sOrigLibNewFnConstPlAsync     = nullptr;
A830LibNewFnConstFcSpecAsyncIMP sOrigLibNewFnConstFcSpecAsync = nullptr;
A830LibNewFnDescAsyncIMP        sOrigLibNewFnDescAsync        = nullptr;
A830LibNewFnDescArchFcAsyncIMP  sOrigLibNewFnDescArchFcAsync  = nullptr;

thread_local int  sFcRangeDepth   = 0;
thread_local bool sFcSingleCalled = false;

void a830HookFcSetIdx(id self, SEL _cmd, const void *value, MTLDataType type, NSUInteger index) {
    if (sFcRangeDepth > 0) sFcSingleCalled = true;
    if (sOrigFcSetIdx) sOrigFcSetIdx(self, _cmd, value, type, index);
    if (value) {
        A830FuncConstBox *box = a830GetOrCreateFcBox(self, true);
        if (box) {
            std::lock_guard<std::mutex> g(box->_lock);
            box->_map.setByIndex(value, static_cast<uint64_t>(type), static_cast<uint32_t>(index));
        }
    }
}

void a830HookFcSetRange(id self, SEL _cmd, const void *values, MTLDataType type, NSRange range) {
    const bool prevSingle = sFcSingleCalled;
    sFcSingleCalled = false;
    ++sFcRangeDepth;
    if (sOrigFcSetRange) sOrigFcSetRange(self, _cmd, values, type, range);
    --sFcRangeDepth;
    const bool delegatedToSingle = sFcSingleCalled;
    sFcSingleCalled = prevSingle;
    if (!delegatedToSingle && values && range.length > 0) {
        A830FuncConstBox *box = a830GetOrCreateFcBox(self, true);
        if (box) {
            std::lock_guard<std::mutex> g(box->_lock);
            box->_map.setRange(values, static_cast<uint64_t>(type),
                               static_cast<uint32_t>(range.location),
                               static_cast<uint32_t>(range.length));
        }
    }
}

void a830HookFcSetName(id self, SEL _cmd, const void *value, MTLDataType type, NSString *name) {
    if (sOrigFcSetName) sOrigFcSetName(self, _cmd, value, type, name);
    if (value && name && name.length > 0) {
        A830FuncConstBox *box = a830GetOrCreateFcBox(self, true);
        if (box) {
            std::lock_guard<std::mutex> g(box->_lock);
            box->_map.setByName(value, static_cast<uint64_t>(type), [name UTF8String]);
        }
    }
}

void a830HookFcReset(id self, SEL _cmd) {
    if (sOrigFcReset) sOrigFcReset(self, _cmd);
    A830FuncConstBox *box = a830GetOrCreateFcBox(self, false);
    if (box) {
        std::lock_guard<std::mutex> g(box->_lock);
        box->_map.reset();
    }
}

void *a830HookFcCopyZone(id self, SEL _cmd, NSZone *zone) {
    void *raw = sOrigFcCopyZone ? sOrigFcCopyZone(self, _cmd, zone) : nullptr;
    if (!raw) return nullptr;
    id cp = (__bridge_transfer id)raw;
    A830FuncConstBox *box = a830GetOrCreateFcBox(self, false);
    if (box) {
        objc_setAssociatedObject(cp, &kA830FcBoxAssocKey, [box a830Clone], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    return (__bridge_retained void *)cp;
}

bool a830IsA830Library(id lib) {
    if (!lib || ![lib respondsToSelector:@selector(device)]) return false;
    id dev = ((id (*)(id, SEL))objc_msgSend)(lib, @selector(device));
    return dev && [dev isKindOfClass:[A830DirectMetalDevice class]];
}

// In-process specialization for _MTLLibrary backed by A830DirectMetalDevice:
// looks up the base MTLFunction locally from the MTLB (zero MTLCompilerService XPC)
// and snapshots resolved MTLFunctionConstantValues onto A830DirectMetalSpecializedFunction
// for nm_air_compile_cached().
id a830SpecializeFromLibrary(id lib,
                             NSString *name,
                             NSString *specializedName,
                             id constantValues,
                             BOOL applyConstants,
                             NSError * __autoreleasing *error,
                             bool *outHandled) {
    if (outHandled) *outHandled = false;
    if (!a830IsA830Library(lib) || !sOrigLibNewFnName || !name || name.length == 0) {
        return nil;
    }

    void *rawBase = sOrigLibNewFnName(lib, @selector(newFunctionWithName:), name);
    id base = rawBase ? (__bridge_transfer id)rawBase : nil;
    if (!base) {
        // Function not found by base name; let original implementation report exact error.
        return nil;
    }

    NSData *bc = [base respondsToSelector:@selector(bitcodeData)] ? [base bitcodeData] : nil;
    if (!bc || bc.length < 4) {
        return nil;
    }

    std::vector<A830AirFuncConstValue> fcs;
    bool missingReq = false;
    bool unexpectedSer = false;
    std::string missingName;
    if (applyConstants) {
        a830ResolveFuncConstants(base, constantValues, fcs, &missingReq, &missingName, &unexpectedSer);
    }

    if (unexpectedSer) {
        // ConstantValues held data not captured by public setters; fall back to orig.
        return nil;
    }

    if (outHandled) *outHandled = true;

    if (applyConstants && missingReq) {
        NSString *msg = [NSString stringWithFormat:@"Required function constant '%s' missing for '%@'",
                         missingName.empty() ? "?" : missingName.c_str(), name];
        a830LogDiagOnce("[A830DirectMetal] specialize FAIL fn=%s: %s",
                    [name UTF8String], [msg UTF8String]);
        if (error) {
            *error = [NSError errorWithDomain:@"MTLLibraryErrorDomain"
                                         code:3 /* MTLLibraryErrorCompileFailure */
                                     userInfo:@{NSLocalizedDescriptionKey: msg}];
        }
        return nil;
    }

    const BOOL hasSpecName = (specializedName && specializedName.length > 0 &&
                              ![specializedName isEqualToString:name]);
    if (!hasSpecName && fcs.empty() && !constantValues) {
        return base;
    }

    NSString *effName = hasSpecName ? specializedName : name;
    return [[A830DirectMetalSpecializedFunction alloc] initWithBaseFunction:base
                                                                       name:effName
                                                              funcConstants:std::move(fcs)
                                                          hasConstantValues:(constantValues != nil)];
}

void *a830HookLibNewFnConstErr(id self, SEL _cmd, NSString *name, id vals,
                               NSError * __autoreleasing *error) {
    bool handled = false;
    id res = a830SpecializeFromLibrary(self, name, nil, vals, YES, error, &handled);
    if (handled) {
        return res ? (__bridge_retained void *)res : nullptr;
    }
    return sOrigLibNewFnConstErr ? sOrigLibNewFnConstErr(self, _cmd, name, vals, error) : nullptr;
}

void *a830HookLibNewFnConstPlErr(id self, SEL _cmd, NSString *name, id vals, id pipelineLib,
                                 NSError * __autoreleasing *error) {
    bool handled = false;
    id res = a830SpecializeFromLibrary(self, name, nil, vals, YES, error, &handled);
    if (handled) {
        return res ? (__bridge_retained void *)res : nullptr;
    }
    return sOrigLibNewFnConstPlErr ? sOrigLibNewFnConstPlErr(self, _cmd, name, vals, pipelineLib, error) : nullptr;
}

void *a830HookLibNewFnConstFcErr(id self, SEL _cmd, NSString *name, id vals, id fnCache,
                                 NSError * __autoreleasing *error) {
    bool handled = false;
    id res = a830SpecializeFromLibrary(self, name, nil, vals, YES, error, &handled);
    if (handled) {
        return res ? (__bridge_retained void *)res : nullptr;
    }
    return sOrigLibNewFnConstFcErr ? sOrigLibNewFnConstFcErr(self, _cmd, name, vals, fnCache, error) : nullptr;
}

void *a830HookLibNewFnConstFcSpecErr(id self, SEL _cmd, NSString *name, id vals, id fnCache,
                                     NSString *specName, NSError * __autoreleasing *error) {
    bool handled = false;
    id res = a830SpecializeFromLibrary(self, name, specName, vals, YES, error, &handled);
    if (handled) {
        return res ? (__bridge_retained void *)res : nullptr;
    }
    return sOrigLibNewFnConstFcSpecErr
               ? sOrigLibNewFnConstFcSpecErr(self, _cmd, name, vals, fnCache, specName, error)
               : nullptr;
}

void *a830HookLibNewFnDescErr(id self, SEL _cmd, id desc, NSError * __autoreleasing *error) {
    if (desc && a830IsA830Library(self)) {
        NSString *name = [desc respondsToSelector:@selector(name)] ? [desc name] : nil;
        NSString *spec = [desc respondsToSelector:@selector(specializedName)] ? [desc specializedName] : nil;
        id vals = [desc respondsToSelector:@selector(constantValues)] ? [desc constantValues] : nil;
        BOOL apply = [desc respondsToSelector:@selector(applyFunctionConstants)]
                         ? [desc applyFunctionConstants]
                         : YES;
        bool handled = false;
        id res = a830SpecializeFromLibrary(self, name, spec, vals, apply, error, &handled);
        if (handled) {
            return res ? (__bridge_retained void *)res : nullptr;
        }
    }
    return sOrigLibNewFnDescErr ? sOrigLibNewFnDescErr(self, _cmd, desc, error) : nullptr;
}

void *a830HookLibNewFnDescArchErr(id self, SEL _cmd, id desc, id destArchive,
                                  NSError * __autoreleasing *error) {
    if (desc && a830IsA830Library(self)) {
        NSString *name = [desc respondsToSelector:@selector(name)] ? [desc name] : nil;
        NSString *spec = [desc respondsToSelector:@selector(specializedName)] ? [desc specializedName] : nil;
        id vals = [desc respondsToSelector:@selector(constantValues)] ? [desc constantValues] : nil;
        BOOL apply = [desc respondsToSelector:@selector(applyFunctionConstants)]
                         ? [desc applyFunctionConstants]
                         : YES;
        bool handled = false;
        id res = a830SpecializeFromLibrary(self, name, spec, vals, apply, error, &handled);
        if (handled) {
            return res ? (__bridge_retained void *)res : nullptr;
        }
    }
    return sOrigLibNewFnDescArchErr ? sOrigLibNewFnDescArchErr(self, _cmd, desc, destArchive, error) : nullptr;
}

void *a830HookLibNewFnDescIntErr(id self, SEL _cmd, id desc, id destArchive, id fnCache,
                                 NSError * __autoreleasing *error) {
    if (desc && a830IsA830Library(self)) {
        NSString *name = [desc respondsToSelector:@selector(name)] ? [desc name] : nil;
        NSString *spec = [desc respondsToSelector:@selector(specializedName)] ? [desc specializedName] : nil;
        id vals = [desc respondsToSelector:@selector(constantValues)] ? [desc constantValues] : nil;
        BOOL apply = [desc respondsToSelector:@selector(applyFunctionConstants)]
                         ? [desc applyFunctionConstants]
                         : YES;
        bool handled = false;
        id res = a830SpecializeFromLibrary(self, name, spec, vals, apply, error, &handled);
        if (handled) {
            return res ? (__bridge_retained void *)res : nullptr;
        }
    }
    return sOrigLibNewFnDescIntErr
               ? sOrigLibNewFnDescIntErr(self, _cmd, desc, destArchive, fnCache, error)
               : nullptr;
}

void a830HookLibNewFnConstAsync(id self, SEL _cmd, NSString *name, id vals,
                                void (^handler)(id<MTLFunction>, NSError *)) {
    if (a830IsA830Library(self)) {
        NSError *err = nil;
        bool handled = false;
        id res = a830SpecializeFromLibrary(self, name, nil, vals, YES, &err, &handled);
        if (handled) {
            if (handler) handler(res, err);
            return;
        }
    }
    if (sOrigLibNewFnConstAsync) sOrigLibNewFnConstAsync(self, _cmd, name, vals, handler);
}

void a830HookLibNewFnConstPlAsync(id self, SEL _cmd, NSString *name, id vals, id pipelineLib,
                                  void (^handler)(id<MTLFunction>, NSError *)) {
    if (a830IsA830Library(self)) {
        NSError *err = nil;
        bool handled = false;
        id res = a830SpecializeFromLibrary(self, name, nil, vals, YES, &err, &handled);
        if (handled) {
            if (handler) handler(res, err);
            return;
        }
    }
    if (sOrigLibNewFnConstPlAsync) sOrigLibNewFnConstPlAsync(self, _cmd, name, vals, pipelineLib, handler);
}

void a830HookLibNewFnConstFcSpecAsync(id self, SEL _cmd, NSString *name, id vals, id fnCache,
                                      NSString *specName, void (^handler)(id<MTLFunction>, NSError *)) {
    if (a830IsA830Library(self)) {
        NSError *err = nil;
        bool handled = false;
        id res = a830SpecializeFromLibrary(self, name, specName, vals, YES, &err, &handled);
        if (handled) {
            if (handler) handler(res, err);
            return;
        }
    }
    if (sOrigLibNewFnConstFcSpecAsync) {
        sOrigLibNewFnConstFcSpecAsync(self, _cmd, name, vals, fnCache, specName, handler);
    }
}

void a830HookLibNewFnDescAsync(id self, SEL _cmd, id desc,
                               void (^handler)(id<MTLFunction>, NSError *)) {
    if (desc && a830IsA830Library(self)) {
        NSString *name = [desc respondsToSelector:@selector(name)] ? [desc name] : nil;
        NSString *spec = [desc respondsToSelector:@selector(specializedName)] ? [desc specializedName] : nil;
        id vals = [desc respondsToSelector:@selector(constantValues)] ? [desc constantValues] : nil;
        BOOL apply = [desc respondsToSelector:@selector(applyFunctionConstants)]
                         ? [desc applyFunctionConstants]
                         : YES;
        NSError *err = nil;
        bool handled = false;
        id res = a830SpecializeFromLibrary(self, name, spec, vals, apply, &err, &handled);
        if (handled) {
            if (handler) handler(res, err);
            return;
        }
    }
    if (sOrigLibNewFnDescAsync) sOrigLibNewFnDescAsync(self, _cmd, desc, handler);
}

void a830HookLibNewFnDescArchFcAsync(id self, SEL _cmd, id desc, id destArchive, id fnCache,
                                    void (^handler)(id<MTLFunction>, NSError *)) {
    if (desc && a830IsA830Library(self)) {
        NSString *name = [desc respondsToSelector:@selector(name)] ? [desc name] : nil;
        NSString *spec = [desc respondsToSelector:@selector(specializedName)] ? [desc specializedName] : nil;
        id vals = [desc respondsToSelector:@selector(constantValues)] ? [desc constantValues] : nil;
        BOOL apply = [desc respondsToSelector:@selector(applyFunctionConstants)]
                         ? [desc applyFunctionConstants]
                         : YES;
        NSError *err = nil;
        bool handled = false;
        id res = a830SpecializeFromLibrary(self, name, spec, vals, apply, &err, &handled);
        if (handled) {
            if (handler) handler(res, err);
            return;
        }
    }
    if (sOrigLibNewFnDescArchFcAsync) {
        sOrigLibNewFnDescArchFcAsync(self, _cmd, desc, destArchive, fnCache, handler);
    }
}

} // anonymous namespace

A830_INTERNAL void a830InstallSpecializationHooks() {
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        // 1. Hook concrete MTLFunctionConstantValuesInternal setters + reset + copyWithZone:
        id fcProbe = [[MTLFunctionConstantValues alloc] init];
        Class fcCls = fcProbe ? object_getClass(fcProbe) : objc_getClass("MTLFunctionConstantValuesInternal");
        if (fcCls) {
            if (Method m = class_getInstanceMethod(fcCls, @selector(setConstantValue:type:atIndex:))) {
                sOrigFcSetIdx = reinterpret_cast<A830FcSetIdxIMP>(
                    method_setImplementation(m, reinterpret_cast<IMP>(a830HookFcSetIdx)));
            }
            if (Method m = class_getInstanceMethod(fcCls, @selector(setConstantValues:type:withRange:))) {
                sOrigFcSetRange = reinterpret_cast<A830FcSetRangeIMP>(
                    method_setImplementation(m, reinterpret_cast<IMP>(a830HookFcSetRange)));
            }
            if (Method m = class_getInstanceMethod(fcCls, @selector(setConstantValue:type:withName:))) {
                sOrigFcSetName = reinterpret_cast<A830FcSetNameIMP>(
                    method_setImplementation(m, reinterpret_cast<IMP>(a830HookFcSetName)));
            }
            if (Method m = class_getInstanceMethod(fcCls, @selector(reset))) {
                sOrigFcReset = reinterpret_cast<A830FcResetIMP>(
                    method_setImplementation(m, reinterpret_cast<IMP>(a830HookFcReset)));
            }
            if (Method m = class_getInstanceMethod(fcCls, @selector(copyWithZone:))) {
                sOrigFcCopyZone = reinterpret_cast<A830CopyZoneIMP>(
                    method_setImplementation(m, reinterpret_cast<IMP>(a830HookFcCopyZone)));
            }
        }

        // 2. Hook all _MTLLibrary specialization entry points (public + MPS/CoreImage SPIs)
        Class libCls = objc_getClass("_MTLLibrary");
        if (libCls) {
            if (Method m = class_getInstanceMethod(libCls, @selector(newFunctionWithName:))) {
                sOrigLibNewFnName = reinterpret_cast<A830LibNewFnNameIMP>(method_getImplementation(m));
            }
            if (sOrigLibNewFnName) {
                if (Method m = class_getInstanceMethod(libCls, @selector(newFunctionWithName:constantValues:error:))) {
                    sOrigLibNewFnConstErr = reinterpret_cast<A830LibNewFnConstErrIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnConstErr)));
                }
                if (Method m = class_getInstanceMethod(libCls, sel_getUid("newFunctionWithName:constantValues:pipelineLibrary:error:"))) {
                    sOrigLibNewFnConstPlErr = reinterpret_cast<A830LibNewFnConstPlErrIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnConstPlErr)));
                }
                if (Method m = class_getInstanceMethod(libCls, sel_getUid("newFunctionWithName:constantValues:functionCache:error:"))) {
                    sOrigLibNewFnConstFcErr = reinterpret_cast<A830LibNewFnConstPlErrIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnConstFcErr)));
                }
                if (Method m = class_getInstanceMethod(libCls, sel_getUid("newFunctionWithName:constantValues:functionCache:specializedName:error:"))) {
                    sOrigLibNewFnConstFcSpecErr = reinterpret_cast<A830LibNewFnConstFcSpecErrIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnConstFcSpecErr)));
                }
                if (Method m = class_getInstanceMethod(libCls, @selector(newFunctionWithDescriptor:error:))) {
                    sOrigLibNewFnDescErr = reinterpret_cast<A830LibNewFnDescErrIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnDescErr)));
                }
                if (Method m = class_getInstanceMethod(libCls, sel_getUid("newFunctionWithDescriptor:destinationArchive:error:"))) {
                    sOrigLibNewFnDescArchErr = reinterpret_cast<A830LibNewFnDescArchErrIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnDescArchErr)));
                }
                if (Method m = class_getInstanceMethod(libCls, sel_getUid("newSpecializedFunctionWithDescriptorInternal:destinationArchive:functionCache:error:"))) {
                    sOrigLibNewFnDescIntErr = reinterpret_cast<A830LibNewFnDescIntErrIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnDescIntErr)));
                }
                if (Method m = class_getInstanceMethod(libCls, @selector(newFunctionWithName:constantValues:completionHandler:))) {
                    sOrigLibNewFnConstAsync = reinterpret_cast<A830LibNewFnConstAsyncIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnConstAsync)));
                }
                if (Method m = class_getInstanceMethod(libCls, sel_getUid("newFunctionWithName:constantValues:pipelineLibrary:completionHandler:"))) {
                    sOrigLibNewFnConstPlAsync = reinterpret_cast<A830LibNewFnConstPlAsyncIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnConstPlAsync)));
                }
                if (Method m = class_getInstanceMethod(libCls, sel_getUid("newFunctionWithName:constantValues:functionCache:specializedName:completionHandler:"))) {
                    sOrigLibNewFnConstFcSpecAsync = reinterpret_cast<A830LibNewFnConstFcSpecAsyncIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnConstFcSpecAsync)));
                }
                if (Method m = class_getInstanceMethod(libCls, @selector(newFunctionWithDescriptor:completionHandler:))) {
                    sOrigLibNewFnDescAsync = reinterpret_cast<A830LibNewFnDescAsyncIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnDescAsync)));
                }
                if (Method m = class_getInstanceMethod(libCls, sel_getUid("newFunctionWithDescriptor:destinationArchive:functionCache:completionHandler:"))) {
                    sOrigLibNewFnDescArchFcAsync = reinterpret_cast<A830LibNewFnDescArchFcAsyncIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnDescArchFcAsync)));
                }
            }
        }
    });
}
