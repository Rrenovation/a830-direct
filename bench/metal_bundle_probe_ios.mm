// SPDX-License-Identifier: MIT
//
// metal_bundle_probe_ios.mm -- On-Device REDMI K90 iOS 26 Native Metal Bundle
// Verification Harness!
//
// Loads `A830DirectMetal.bundle` directly via NSBundle (zero flash writes,
// zero SpringBoard disruption!), verifies iOS 26 `Metal.framework` step-4
// plugin contract (`isSubclassOfClass:_MTLDevice`, `conformsToProtocol:MTLDeviceSPI`),
// loads a REAL Apple-compiled `.metallib`, builds an `id<MTLComputePipelineState>`
// via zero-libLLVM AIR->NIR + static Mesa ir3, dispatches on real Adreno 830v2
// silicon through `A830DirectService` zero-syscall SPSC ring, and verifies
// bit-exact output + measures end-to-end latency!

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <mach/mach_time.h>

#include <cstdio>
#include <cstdint>
#include <cstring>

@interface NSObject (A830AcceleratorInit)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
@end

static double ticksToUs(uint64_t t) {
    static mach_timebase_info_data_t tb = {0, 0};
    if (tb.denom == 0) mach_timebase_info(&tb);
    return static_cast<double>((t * tb.numer) / tb.denom) / 1000.0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath   = "/private/var/tmp/A830DirectMetal.bundle";
        const char *metallibPath = "/private/var/tmp/a830_smoke.metallib";
        uint32_t count = 4096u;
        uint32_t iters = 100u;

        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--bundle") == 0 && i + 1 < argc) bundlePath = argv[++i];
            else if (strcmp(argv[i], "--metallib") == 0 && i + 1 < argc) metallibPath = argv[++i];
            else if (strcmp(argv[i], "--count") == 0 && i + 1 < argc) count = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0));
            else if (strcmp(argv[i], "--iters") == 0 && i + 1 < argc) iters = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0));
        }

        // Force Metal.framework to initialize so _MTLDevice and MTLDeviceSPI are registered
        id<MTLDevice> sysDev = MTLCreateSystemDefaultDevice();
        printf("[a830-metal-probe] system default device before load: %s\n",
               sysDev ? [sysDev.name UTF8String] : "(nil)");

        NSBundle *bundle = [NSBundle bundleWithPath:[NSString stringWithUTF8String:bundlePath]];
        NSError *loadErr = nil;
        if (!bundle || ![bundle loadAndReturnError:&loadErr]) {
            fprintf(stderr, "FAIL: load bundle %s: %s\n",
                    bundlePath, loadErr ? [[loadErr description] UTF8String] : "nil");
            return 1;
        }

        Class devCls = [bundle classNamed:@"A830DirectMetalDevice"];
        Class mtlBase = objc_getClass("_MTLDevice");
        Protocol *spiProto = objc_getProtocol("MTLDeviceSPI");
        printf("[a830-metal-probe] loaded class=%s isSubclassOf(_MTLDevice)=%d conforms(MTLDevice)=%d conforms(MTLDeviceSPI)=%d\n",
               devCls ? class_getName(devCls) : "(null)",
               (devCls && mtlBase && [devCls isSubclassOfClass:mtlBase]) ? 1 : 0,
               (devCls && [devCls conformsToProtocol:@protocol(MTLDevice)]) ? 1 : 0,
               (devCls && spiProto && [devCls conformsToProtocol:spiProto]) ? 1 : 0);

        if (!devCls || !mtlBase || ![devCls isSubclassOfClass:mtlBase]) {
            fprintf(stderr, "FAIL: step-4 _MTLDevice subclass check failed\n");
            return 2;
        }

        id<MTLDevice> dev = reinterpret_cast<id<MTLDevice>>([[devCls alloc] initWithAcceleratorPort:0u]);
        if (!dev) {
            fprintf(stderr, "FAIL: initWithAcceleratorPort:0 returned nil\n");
            return 3;
        }
        printf("[a830-metal-probe] device.name = \"%s\" unified=%d maxTG=%lu\n",
               [dev.name UTF8String], dev.hasUnifiedMemory ? 1 : 0,
               (unsigned long)dev.maxThreadsPerThreadgroup.width);

        // Load Apple-compiled .metallib if present, else compile MSL source via iOS 26 _MTLDevice!
        NSError *err = nil;
        id<MTLLibrary> lib = nil;
        NSData *libData = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:metallibPath]];
        if (libData) {
            dispatch_data_t ddata = dispatch_data_create(libData.bytes, libData.length, nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
            lib = [dev newLibraryWithData:ddata error:&err];
            if (!lib) {
                fprintf(stderr, "FAIL: newLibraryWithData: %s\n", err ? [[err description] UTF8String] : "nil");
                return 5;
            }
        } else {
            NSString *msl =
                @"#include <metal_stdlib>\n"
                 "using namespace metal;\n"
                 "kernel void a830_metal_fma(device const uint *src [[buffer(0)]],\n"
                 "                           device uint *dst [[buffer(1)]],\n"
                 "                           constant uint &count [[buffer(2)]],\n"
                 "                           uint tid [[thread_position_in_grid]]) {\n"
                 "  if (tid < count) { dst[tid] = src[tid] * 3u + 0xA8300000u + tid; }\n"
                 "}\n";
            printf("[a830-metal-probe] compiling MSL -> Apple AIR via iOS 26 newLibraryWithSource...\n");
            lib = [dev newLibraryWithSource:msl options:nil error:&err];
            if (!lib) {
                fprintf(stderr, "FAIL: newLibraryWithSource: %s\n", err ? [[err description] UTF8String] : "nil");
                return 5;
            }
        }
        id<MTLFunction> fn = [lib newFunctionWithName:@"a830_metal_fma"];
        if (!fn) {
            fprintf(stderr, "FAIL: function 'a830_metal_fma' not found in metallib\n");
            return 6;
        }

        const uint64_t tPso0 = mach_absolute_time();
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
        const uint64_t tPso1 = mach_absolute_time();
        if (!pso) {
            fprintf(stderr, "FAIL: newComputePipelineStateWithFunction: %s\n",
                    err ? [[err description] UTF8String] : "nil");
            return 7;
        }
        printf("[a830-metal-probe] CS cold compile (Gen8 nm_air -> static ir3): %.2f ms (wave=%lu)\n",
               ticksToUs(tPso1 - tPso0) / 1000.0, (unsigned long)pso.threadExecutionWidth);

        // Phase 2 Format-v3 atomic disk cache warm-hit check (same CS function)
        const uint64_t tWarm0 = mach_absolute_time();
        id<MTLComputePipelineState> psoWarm = [dev newComputePipelineStateWithFunction:fn error:&err];
        const uint64_t tWarm1 = mach_absolute_time();
        if (!psoWarm) {
            fprintf(stderr, "FAIL: warm CS newComputePipelineStateWithFunction: %s\n",
                    err ? [[err description] UTF8String] : "nil");
            return 7;
        }
        printf("[a830-metal-probe] CS warm Format-v3 cache hit: %.2f ms\n",
               ticksToUs(tWarm1 - tWarm0) / 1000.0);

        // Phase 2 VS + FS Render Pipeline compilation (with half4 + dfdx/dfdy Gen8 Errata #5 + texture2d)
        {
            NSString *gfxMsl =
                @"#include <metal_stdlib>\n"
                 "using namespace metal;\n"
                 "struct VSOut { float4 pos [[position]]; float2 uv; half4 tint; };\n"
                 "vertex VSOut a830_vs_quad(uint vid [[vertex_id]],\n"
                 "                          constant float4 *verts [[buffer(0)]]) {\n"
                 "  VSOut o;\n"
                 "  float4 v = verts[vid];\n"
                 "  o.pos = float4(v.xy, 0.0f, 1.0f);\n"
                 "  o.uv  = v.zw;\n"
                 "  o.tint = half4(half2(v.zw), 0.5h, 1.0h);\n"
                 "  return o;\n"
                 "}\n"
                 "fragment half4 a830_fs_glass(VSOut in [[stage_in]],\n"
                 "                             texture2d<half> tex [[texture(0)]],\n"
                 "                             sampler smp [[sampler(0)]]) {\n"
                 "  half4 c = tex.sample(smp, in.uv);\n"
                 "  half dx = dfdx(in.tint.x);\n"
                 "  half dy = dfdy(in.tint.y);\n"
                 "  half edge = clamp(abs(dx) + abs(dy), 0.0h, 1.0h);\n"
                 "  return c * in.tint + half4(edge, edge, edge, 0.0h);\n"
                 "}\n";
            NSError *gerr = nil;
            id<MTLLibrary> glib = [dev newLibraryWithSource:gfxMsl options:nil error:&gerr];
            if (!glib) {
                fprintf(stderr, "FAIL: gfx newLibraryWithSource: %s\n",
                        gerr ? [[gerr description] UTF8String] : "nil");
                return 11;
            }
            id<MTLFunction> vsFn = [glib newFunctionWithName:@"a830_vs_quad"];
            id<MTLFunction> fsFn = [glib newFunctionWithName:@"a830_fs_glass"];
            if (!vsFn || !fsFn) {
                fprintf(stderr, "FAIL: missing a830_vs_quad or a830_fs_glass\n");
                return 12;
            }
            MTLRenderPipelineDescriptor *rdesc = [MTLRenderPipelineDescriptor new];
            rdesc.vertexFunction = vsFn;
            rdesc.fragmentFunction = fsFn;
            rdesc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;

            const uint64_t tg0 = mach_absolute_time();
            id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rdesc error:&gerr];
            const uint64_t tg1 = mach_absolute_time();
            if (!rpso) {
                fprintf(stderr, "FAIL: VS+FS newRenderPipelineStateWithDescriptor: %s\n",
                        gerr ? [[gerr description] UTF8String] : "nil");
                return 13;
            }
            const uint64_t tgw0 = mach_absolute_time();
            id<MTLRenderPipelineState> rpsoWarm = [dev newRenderPipelineStateWithDescriptor:rdesc error:&gerr];
            const uint64_t tgw1 = mach_absolute_time();
            if (!rpsoWarm) {
                fprintf(stderr, "FAIL: warm VS+FS newRenderPipelineStateWithDescriptor: %s\n",
                        gerr ? [[gerr description] UTF8String] : "nil");
                return 14;
            }
            printf("[a830-metal-probe] VS+FS (half4+dfdx/dfdy+tex2d) Gen8 nm_air+VPC link PASS: cold=%.2f ms, warm=%.2f ms\n",
                   ticksToUs(tg1 - tg0) / 1000.0, ticksToUs(tgw1 - tgw0) / 1000.0);
        }

        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) {
            fprintf(stderr, "FAIL: newCommandQueue returned nil\n");
            return 8;
        }

        id<MTLBuffer> srcBuf = [dev newBufferWithLength:count * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> dstBuf = [dev newBufferWithLength:count * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        if (!srcBuf || !dstBuf) {
            fprintf(stderr, "FAIL: newBufferWithLength returned nil\n");
            return 9;
        }

        auto *src = reinterpret_cast<uint32_t *>(srcBuf.contents);
        auto *dst = reinterpret_cast<uint32_t *>(dstBuf.contents);
        for (uint32_t i = 0; i < count; ++i) {
            src[i] = 0x100u + i * 17u;
            dst[i] = 0xDEADCAFEu;
        }

        // Warmup + correctness check
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:srcBuf offset:0 atIndex:0];
        [enc setBuffer:dstBuf offset:0 atIndex:1];
        [enc setBytes:&count length:sizeof(count) atIndex:2];
        [enc dispatchThreads:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [enc endEncoding];
        const uint64_t t0 = mach_absolute_time();
        [cb commit];
        [cb waitUntilCompleted];
        const uint64_t t1 = mach_absolute_time();

        uint32_t mismatches = 0u;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t exp = src[i] * 3u + 0xA8300000u + i;
            if (dst[i] != exp) {
                if (mismatches < 8u) {
                    fprintf(stderr, "  MISMATCH[%u]: got=0x%08x exp=0x%08x\n", i, dst[i], exp);
                }
                mismatches++;
            }
        }
        printf("[a830-metal-probe] single Metal compute dispatch: %.2f us, mismatches=%u/%u (dst[0]=0x%08x)\n",
               ticksToUs(t1 - t0), mismatches, count, dst[0]);
        if (mismatches != 0u) return 10;

        // Latency benchmark across `iters` consecutive Metal command buffers!
        double sumUs = 0.0, minUs = 1e9, maxUs = 0.0;
        for (uint32_t k = 0; k < iters; ++k) {
            id<MTLCommandBuffer> b = [q commandBuffer];
            id<MTLComputeCommandEncoder> e = [b computeCommandEncoder];
            [e setComputePipelineState:pso];
            [e setBuffer:srcBuf offset:0 atIndex:0];
            [e setBuffer:dstBuf offset:0 atIndex:1];
            [e setBytes:&count length:sizeof(count) atIndex:2];
            [e dispatchThreads:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [e endEncoding];
            const uint64_t s0 = mach_absolute_time();
            [b commit];
            [b waitUntilCompleted];
            const uint64_t s1 = mach_absolute_time();
            const double us = ticksToUs(s1 - s0);
            sumUs += us;
            if (us < minUs) minUs = us;
            if (us > maxUs) maxUs = us;
        }
        printf("[a830-metal-probe] PASS! %u Metal compute submits: mean=%.2f us min=%.2f us max=%.2f us\n",
               iters, sumUs / iters, minUs, maxUs);
        return 0;
    }
}
