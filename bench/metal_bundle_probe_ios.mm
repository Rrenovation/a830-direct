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
#import <IOSurface/IOSurfaceRef.h>
#import <objc/runtime.h>
#import <mach/mach_time.h>

#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

@interface NSObject (A830AcceleratorInit)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
- (BOOL)a830CompressLinearTexture:(id<MTLTexture>)src toUbwc5Texture:(id<MTLTexture>)dst;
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

        // =========================================================================
        // Phase 3 Silicon Test A: Real 3D Triangle (SYSMEM 256x256 + Multi-Tile 12 MiB GMEM IB2 1024x640!)
        // =========================================================================
        {
            NSString *triMsl =
                @"#include <metal_stdlib>\n"
                 "using namespace metal;\n"
                 "struct TriOut { float4 pos [[position]]; float4 col; };\n"
                 "vertex TriOut a830_tri_vs(uint vid [[vertex_id]]) {\n"
                 "  const float2 pts[6] = {\n"
                 "    float2(0.0f, 0.75f), float2(-0.75f, -0.75f), float2(0.75f, -0.75f),\n"
                 "    float2(0.60f, -0.40f), float2(0.99f, -0.40f), float2(0.99f, -0.99f)\n"
                 "  };\n"
                 "  TriOut o;\n"
                 "  o.pos = float4(pts[vid], 0.0f, 1.0f);\n"
                 "  o.col = (vid < 3u) ? float4(1.0f, 0.25f, 0.125f, 1.0f) : float4(0.125f, 1.0f, 0.25f, 1.0f);\n"
                 "  return o;\n"
                 "}\n"
                 "fragment float4 a830_tri_fs(TriOut in [[stage_in]]) {\n"
                 "  return in.col;\n"
                 "}\n";
            NSError *terr = nil;
            id<MTLLibrary> tlib = [dev newLibraryWithSource:triMsl options:nil error:&terr];
            if (!tlib) { fprintf(stderr, "FAIL: tri MSL: %s\n", terr ? [[terr description] UTF8String] : "nil"); return 20; }
            MTLRenderPipelineDescriptor *rdesc = [MTLRenderPipelineDescriptor new];
            rdesc.vertexFunction = [tlib newFunctionWithName:@"a830_tri_vs"];
            rdesc.fragmentFunction = [tlib newFunctionWithName:@"a830_tri_fs"];
            rdesc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            id<MTLRenderPipelineState> triPso = [dev newRenderPipelineStateWithDescriptor:rdesc error:&terr];
            if (!triPso) { fprintf(stderr, "FAIL: tri PSO: %s\n", terr ? [[terr description] UTF8String] : "nil"); return 21; }

            for (int modeIdx = 0; modeIdx < 2; ++modeIdx) {
                const bool isGmem = (modeIdx == 1);
                const char *modeName = isGmem ? "gmem" : "sysmem";
                const uint32_t rtW = isGmem ? 1024u : 256u; // 1024x640 + 2 draws -> true 2x2 (960x512) GMEM IB2!
                const uint32_t rtH = isGmem ? 640u  : 256u;
                setenv("A830_RENDER_MODE", modeName, 1);

                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                              width:rtW height:rtH mipmapped:NO];
                td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                td.storageMode = MTLStorageModeShared;
                id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
                if (!rt) { fprintf(stderr, "FAIL: tri RT alloc\n"); return 22; }

                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = rt;
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.8, 1.0);

                id<MTLCommandBuffer> rcb = [q commandBuffer];
                id<MTLRenderCommandEncoder> renc = [rcb renderCommandEncoderWithDescriptor:rpd];
                [renc setRenderPipelineState:triPso];
                [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                if (isGmem) {
                    // 2nd draw crosses both x=960 & y=512 seams into tile (1,1) and activates 2x2 GMEM IB2!
                    [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:3 vertexCount:3];
                }
                [renc endEncoding];
                const uint64_t rt0 = mach_absolute_time();
                [rcb commit];
                [rcb waitUntilCompleted];
                const uint64_t rt1 = mach_absolute_time();

                std::vector<uint8_t> px(rtW * rtH * 4u, 0u);
                [rt getBytes:px.data() bytesPerRow:rtW * 4u fromRegion:MTLRegionMake2D(0, 0, rtW, rtH) mipmapLevel:0];
                // BGRA8: corner (4,4) = clear ~(204,51,26,255); center = tri1 ~(32,64,255,255); tile(1,1) (980,560) = tri2 ~(64,255,32,255)
                const uint8_t *bg = &px[(4u * rtW + 4u) * 4u];
                const uint8_t *fg = &px[((rtH / 2u) * rtW + (rtW / 2u)) * 4u];
                const bool bgOk = (bg[0] >= 195 && bg[0] <= 215 && bg[1] >= 44 && bg[1] <= 58 && bg[2] >= 18 && bg[2] <= 34 && bg[3] == 255);
                const bool fgOk = (fg[0] >= 24 && fg[0] <= 40 && fg[1] >= 56 && fg[1] <= 72 && fg[2] >= 248 && fg[3] == 255);
                bool t11Ok = true;
                if (isGmem) {
                    const uint8_t *t11 = &px[(560u * rtW + 980u) * 4u];
                    t11Ok = (t11[0] >= 56 && t11[0] <= 72 && t11[1] >= 248 && t11[2] >= 24 && t11[2] <= 40 && t11[3] == 255);
                    printf("[a830-metal-probe] 3D Triangle (%s, %ux%u 2x2-tile IB2): %.2f us | bg=%u,%u,%u,%u fg=%u,%u,%u,%u tile11=%u,%u,%u,%u -> %s\n",
                           modeName, rtW, rtH, ticksToUs(rt1 - rt0),
                           bg[0], bg[1], bg[2], bg[3], fg[0], fg[1], fg[2], fg[3],
                           t11[0], t11[1], t11[2], t11[3],
                           (bgOk && fgOk && t11Ok) ? "PASS" : "FAIL");
                } else {
                    printf("[a830-metal-probe] 3D Triangle (%s, %ux%u): %.2f us | bg=%u,%u,%u,%u fg=%u,%u,%u,%u -> %s\n",
                           modeName, rtW, rtH, ticksToUs(rt1 - rt0),
                           bg[0], bg[1], bg[2], bg[3], fg[0], fg[1], fg[2], fg[3],
                           (bgOk && fgOk) ? "PASS" : "FAIL");
                }
                if (!bgOk || !fgOk || !t11Ok) return 23 + modeIdx;
            }
            unsetenv("A830_RENDER_MODE");
        }

        // =========================================================================
        // Phase 3 Silicon Test B: 2-Pass Render-to-Texture (Pass1 GMEM -> Pass2 Sample + dfdx/dfdy)
        // =========================================================================
        {
            NSString *mpMsl =
                @"#include <metal_stdlib>\n"
                 "using namespace metal;\n"
                 "struct QuadOut { float4 pos [[position]]; float2 uv; };\n"
                 "vertex QuadOut a830_fsq_vs(uint vid [[vertex_id]]) {\n"
                 "  const float2 p[3] = { float2(-1.0f, -1.0f), float2(3.0f, -1.0f), float2(-1.0f, 3.0f) };\n"
                 "  QuadOut o;\n"
                 "  o.pos = float4(p[vid], 0.0f, 1.0f);\n"
                 "  o.uv  = p[vid] * 0.5f + 0.5f;\n"
                 "  return o;\n"
                 "}\n"
                 "fragment half4 a830_pass1_fs(QuadOut in [[stage_in]]) {\n"
                 "  return half4(0.0h, 1.0h, 0.5h, 1.0h);\n"
                 "}\n"
                 "fragment half4 a830_pass2_fs(QuadOut in [[stage_in]],\n"
                 "                             texture2d<half> tex [[texture(0)]],\n"
                 "                             sampler smp [[sampler(0)]]) {\n"
                 "  half4 c = tex.sample(smp, in.uv);\n"
                 "  half d = abs(dfdx(c.g)) + abs(dfdy(c.g));\n"
                 "  return half4(c.b, c.g * 0.5h + d, 0.25h, 1.0h);\n"
                 "}\n";
            NSError *merr = nil;
            id<MTLLibrary> mlib = [dev newLibraryWithSource:mpMsl options:nil error:&merr];
            if (!mlib) { fprintf(stderr, "FAIL: mp MSL: %s\n", merr ? [[merr description] UTF8String] : "nil"); return 30; }
            id<MTLFunction> vs = [mlib newFunctionWithName:@"a830_fsq_vs"];
            MTLRenderPipelineDescriptor *d1 = [MTLRenderPipelineDescriptor new];
            d1.vertexFunction = vs; d1.fragmentFunction = [mlib newFunctionWithName:@"a830_pass1_fs"];
            d1.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            MTLRenderPipelineDescriptor *d2 = [MTLRenderPipelineDescriptor new];
            d2.vertexFunction = vs; d2.fragmentFunction = [mlib newFunctionWithName:@"a830_pass2_fs"];
            d2.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:d1 error:&merr];
            id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:d2 error:&merr];
            if (!pso1 || !pso2) { fprintf(stderr, "FAIL: mp PSO\n"); return 31; }

            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:128 height:128 mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModeShared;
            id<MTLTexture> rt1 = [dev newTextureWithDescriptor:td];
            id<MTLTexture> rt2 = [dev newTextureWithDescriptor:td];
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterLinear;
            sd.magFilter = MTLSamplerMinMagFilterLinear;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];

            id<MTLCommandBuffer> cb2 = [q commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = rt1;
            rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e1 = [cb2 renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:pso1];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e1 endEncoding];

            MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp2.colorAttachments[0].texture = rt2;
            rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e2 = [cb2 renderCommandEncoderWithDescriptor:rp2];
            [e2 setRenderPipelineState:pso2];
            [e2 setFragmentTexture:rt1 atIndex:0];
            [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e2 endEncoding];
            [cb2 commit];
            [cb2 waitUntilCompleted];

            std::vector<uint8_t> px(128u * 128u * 4u, 0u);
            [rt2 getBytes:px.data() bytesPerRow:128u * 4u fromRegion:MTLRegionMake2D(0, 0, 128, 128) mipmapLevel:0];
            // Expect BGRA = (0.25, 0.5, 0.5, 1.0) -> (64, 128, 128, 255)
            const uint8_t *c = &px[(64u * 128u + 64u) * 4u];
            const bool ok = (c[0] >= 56 && c[0] <= 72 && c[1] >= 120 && c[1] <= 136 && c[2] >= 120 && c[2] <= 136 && c[3] == 255);
            printf("[a830-metal-probe] 2-Pass GMEM Render-to-Texture + dfdx/dfdy: px(BGRA)=%u,%u,%u,%u -> %s\n",
                   c[0], c[1], c[2], c[3], ok ? "PASS" : "FAIL");
            if (!ok) return 32;
        }

        // =========================================================================
        // Phase 3 Silicon Test C: YCbCr 420v (500) 2-Plane Zero-Copy IOSurface Sampling
        // =========================================================================
        {
            NSDictionary *plane0 = @{
                (id)kIOSurfacePlaneWidth: @64,
                (id)kIOSurfacePlaneHeight: @64,
                (id)kIOSurfacePlaneBytesPerElement: @1,
                (id)kIOSurfacePlaneBytesPerRow: @64,
                (id)kIOSurfacePlaneOffset: @0,
                (id)kIOSurfacePlaneSize: @(64 * 64),
            };
            NSDictionary *plane1 = @{
                (id)kIOSurfacePlaneWidth: @32,
                (id)kIOSurfacePlaneHeight: @32,
                (id)kIOSurfacePlaneBytesPerElement: @2,
                (id)kIOSurfacePlaneBytesPerRow: @64,
                (id)kIOSurfacePlaneOffset: @(64 * 64),
                (id)kIOSurfacePlaneSize: @(64 * 32),
            };
            NSDictionary *sprops = @{
                (id)kIOSurfaceWidth: @64,
                (id)kIOSurfaceHeight: @64,
                (id)kIOSurfacePixelFormat: @(0x34323076u), // '420v' -> NM_FMT_YCBCR_420V (500)
                (id)kIOSurfacePlaneInfo: @[plane0, plane1],
                (id)kIOSurfaceAllocSize: @(64 * 64 + 64 * 32),
            };
            IOSurfaceRef ysurf = IOSurfaceCreate((__bridge CFDictionaryRef)sprops);
            if (!ysurf) { fprintf(stderr, "FAIL: YCbCr 420v IOSurfaceCreate\n"); return 40; }
            IOSurfaceLock(ysurf, 0, nullptr);
            std::memset(IOSurfaceGetBaseAddressOfPlane(ysurf, 0), 200, 64 * 64); // Y=200
            uint8_t *uv = reinterpret_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(ysurf, 1));
            for (int i = 0; i < 32 * 32; ++i) { uv[i * 2 + 0] = 128; uv[i * 2 + 1] = 128; } // Neutral Cb=128, Cr=128
            IOSurfaceUnlock(ysurf, 0, nullptr);

            MTLTextureDescriptor *ytd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                           width:64 height:64 mipmapped:NO];
            ytd.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> ytex = [dev newTextureWithDescriptor:ytd iosurface:ysurf plane:0];
            if (!ytex) { CFRelease(ysurf); fprintf(stderr, "FAIL: YCbCr texture wrap\n"); return 41; }

            NSString *yMsl =
                @"#include <metal_stdlib>\n"
                 "using namespace metal;\n"
                 "struct YOut { float4 pos [[position]]; float2 uv; };\n"
                 "vertex YOut a830_y_vs(uint vid [[vertex_id]]) {\n"
                 "  const float2 p[3] = { float2(-1.0f, -1.0f), float2(3.0f, -1.0f), float2(-1.0f, 3.0f) };\n"
                 "  YOut o; o.pos = float4(p[vid], 0.0f, 1.0f); o.uv = p[vid] * 0.5f + 0.5f; return o;\n"
                 "}\n"
                 "fragment float4 a830_y_fs(YOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
                 "  return t.sample(s, in.uv);\n"
                 "}\n";
            NSError *yerr = nil;
            id<MTLLibrary> ylib = [dev newLibraryWithSource:yMsl options:nil error:&yerr];
            MTLRenderPipelineDescriptor *yd = [MTLRenderPipelineDescriptor new];
            yd.vertexFunction = [ylib newFunctionWithName:@"a830_y_vs"];
            yd.fragmentFunction = [ylib newFunctionWithName:@"a830_y_fs"];
            yd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            id<MTLRenderPipelineState> ypso = [dev newRenderPipelineStateWithDescriptor:yd error:&yerr];
            if (!ypso) { CFRelease(ysurf); fprintf(stderr, "FAIL: YCbCr PSO\n"); return 42; }

            MTLTextureDescriptor *outd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                            width:64 height:64 mipmapped:NO];
            outd.usage = MTLTextureUsageRenderTarget;
            outd.storageMode = MTLStorageModeShared;
            id<MTLTexture> yrt = [dev newTextureWithDescriptor:outd];
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];

            MTLRenderPassDescriptor *yrp = [MTLRenderPassDescriptor renderPassDescriptor];
            yrp.colorAttachments[0].texture = yrt;
            yrp.colorAttachments[0].loadAction = MTLLoadActionClear;
            yrp.colorAttachments[0].storeAction = MTLStoreActionStore;

            id<MTLCommandBuffer> ycb = [q commandBuffer];
            id<MTLRenderCommandEncoder> ye = [ycb renderCommandEncoderWithDescriptor:yrp];
            [ye setRenderPipelineState:ypso];
            [ye setFragmentTexture:ytex atIndex:0];
            [ye setFragmentSamplerState:smp atIndex:0];
            [ye drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [ye endEncoding];
            [ycb commit];
            [ycb waitUntilCompleted];

            std::vector<uint8_t> ypx(64u * 64u * 4u, 0u);
            [yrt getBytes:ypx.data() bytesPerRow:64u * 4u fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
            const uint8_t *p = &ypx[(32u * 64u + 32u) * 4u];
            // Adreno raw 2-plane R8_G8B8 samples (Cr, Y, Cb, 1.0) or (B=Cb~128, G=Y~200, R=Cr~128, A=255)
            const bool yOk = (p[3] == 255 && (p[0] >= 115 && p[0] <= 215) && (p[1] >= 115 && p[1] <= 215) && (p[2] >= 115 && p[2] <= 215));
            printf("[a830-metal-probe] YCbCr 420v (500) 2-Plane Zero-Copy IOSurface: px(BGRA)=%u,%u,%u,%u -> %s\n",
                   p[0], p[1], p[2], p[3], yOk ? "PASS" : "FAIL");
            CFRelease(ysurf);
            if (!yOk) return 43;
        }

        // =========================================================================
        // Phase 3 Silicon Test D: 3D Frame -> Adreno 830v2 A2D UBWC 5.0 Hardware Compression
        // =========================================================================
        {
            MTLTextureDescriptor *srcD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                            width:1206 height:2622 mipmapped:NO];
            srcD.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            srcD.storageMode = MTLStorageModeShared;
            id<MTLTexture> linRt = [dev newTextureWithDescriptor:srcD];

            MTLTextureDescriptor *ubwcD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                             width:1206 height:2622 mipmapped:NO];
            ubwcD.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            ubwcD.storageMode = MTLStorageModePrivate;
            ubwcD.allowGPUOptimizedContents = YES;
            id<MTLTexture> ubwcRt = [dev newTextureWithDescriptor:ubwcD];
            if (!linRt || !ubwcRt) { fprintf(stderr, "FAIL: UBWC5 RT alloc\n"); return 50; }

            id<MTLCommandBuffer> ucb = [q commandBuffer];
            MTLRenderPassDescriptor *urp = [MTLRenderPassDescriptor renderPassDescriptor];
            urp.colorAttachments[0].texture = linRt;
            urp.colorAttachments[0].loadAction = MTLLoadActionClear;
            urp.colorAttachments[0].storeAction = MTLStoreActionStore;
            urp.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.75, 0.5, 1.0);
            id<MTLRenderCommandEncoder> ue = [ucb renderCommandEncoderWithDescriptor:urp];
            [ue endEncoding];

            id<MTLBlitCommandEncoder> be = [ucb blitCommandEncoder];
            const BOOL compOk = [static_cast<id>(be) a830CompressLinearTexture:linRt toUbwc5Texture:ubwcRt];
            [be endEncoding];
            const uint64_t ut0 = mach_absolute_time();
            [ucb commit];
            [ucb waitUntilCompleted];
            const uint64_t ut1 = mach_absolute_time();

            uint8_t samplePx[4]{};
            [linRt getBytes:samplePx bytesPerRow:4 fromRegion:MTLRegionMake2D(600, 1300, 1, 1) mipmapLevel:0];
            const bool linOk = (samplePx[0] >= 120 && samplePx[0] <= 136 &&
                                samplePx[1] >= 184 && samplePx[1] <= 200 &&
                                samplePx[2] >= 56  && samplePx[2] <= 72 &&
                                samplePx[3] == 255);
            printf("[a830-metal-probe] 3D RT (1206x2622) -> A2D UBWC 5.0 Hardware Compress: %.2f us (ok=%d, linBGRA=%u,%u,%u,%u) -> %s\n",
                   ticksToUs(ut1 - ut0), compOk ? 1 : 0,
                   samplePx[0], samplePx[1], samplePx[2], samplePx[3],
                   (compOk && linOk) ? "PASS" : "FAIL");
            if (!compOk || !linOk) return 51;
        }

        printf("[a830-metal-probe] ALL PHASE 2 + PHASE 3 REAL-SILICON TESTS PASSED!\n");
        return 0;
    }
}
