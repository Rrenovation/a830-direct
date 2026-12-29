// SPDX-License-Identifier: MIT
//
// quartzcore_120hz_probe_ios.mm -- Phase 4 Real Apple iOS 26 QuartzCore 120 Hz
// A/B Benchmark on REDMI K90 (SM8750 / Adreno 830v2 0x44050001)!
//
// Drives Apple's real `QuartzCore.framework` (`CARenderer` + `CA::OGL::MetalContext`
// + real Apple QuartzCore Metal shaders & AIR bitcode!) over an animated multi-layer
// SpringBoard-style UI hierarchy (`CALayer`, `CAGradientLayer`, `CAShapeLayer`,
// rounded-corner clips, alpha compositing, 3D/2D transforms) at native REDMI K90
// `1206x2622` resolution:
//   - Baseline: stock `AnnibaleMetal` (Mesa Gallium + AnnibaleGPU)
//   - Direct  : pure C++20 `A830DirectMetal.bundle` (zero Rust, zero Gallium,
//               zero libLLVM, Gen8 nm_air + pm4-a830 + A830DirectService 0-syscall ring
//               + optional A2D UBWC 5.0 hardware compression)
//
// Compares rendered pixels (visual fidelity check) and reports frame latency
// P50 / P95 / P99 / Max / FPS against the 120 Hz (8.33 ms) budget!

#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <QuartzCore/QuartzCore.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurfaceRef.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <mach/mach_time.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

@interface NSObject (A830QuartzCoreProbeSPI)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
- (BOOL)a830CompressLinearTexture:(id<MTLTexture>)src toUbwc5Texture:(id<MTLTexture>)dst;
- (uint32_t)a830GpuFreqMhz;
@end

static double ticksToMs(uint64_t t) {
    static mach_timebase_info_data_t tb = {0, 0};
    if (tb.denom == 0) mach_timebase_info(&tb);
    return static_cast<double>((t * tb.numer) / tb.denom) / 1e6;
}

static CGColorRef makeColor(CGColorSpaceRef cs, CGFloat r, CGFloat g, CGFloat b, CGFloat a) {
    CGFloat comps[4] = { r, g, b, a };
    return CGColorCreate(cs, comps);
}

struct SceneHandles {
    CALayer *root = nil;
    std::vector<CALayer *> cards;
    std::vector<CALayer *> icons;
};

static SceneHandles buildSpringBoardScene(CGFloat w, CGFloat h, CGColorSpaceRef cs) {
    SceneHandles sh;
    CAGradientLayer *root = [CAGradientLayer layer];
    root.frame = CGRectMake(0, 0, w, h);
    root.contentsScale = 1.0;
    CGColorRef cTop = makeColor(cs, 0.08, 0.14, 0.30, 1.0);
    CGColorRef cMid = makeColor(cs, 0.18, 0.30, 0.56, 1.0);
    CGColorRef cBot = makeColor(cs, 0.06, 0.09, 0.18, 1.0);
    root.backgroundColor = cTop;
    root.colors = @[(__bridge id)cTop, (__bridge id)cMid, (__bridge id)cBot];
    root.startPoint = CGPointMake(0.0, 0.0);
    root.endPoint   = CGPointMake(1.0, 1.0);
    [root setNeedsDisplay];
    CGColorRelease(cTop); CGColorRelease(cMid); CGColorRelease(cBot);

    // 4x6 grid of rounded app icons (24 alpha-blended rounded-corner layers)
    const CGFloat padX = w * 0.06;
    const CGFloat gapX = w * 0.04;
    const CGFloat iconSz = (w - 2.0 * padX - 3.0 * gapX) / 4.0;
    for (int row = 0; row < 6; ++row) {
        for (int col = 0; col < 4; ++col) {
            CALayer *ic = [CALayer layer];
            ic.frame = CGRectMake(padX + col * (iconSz + gapX),
                                  h * 0.10 + row * (iconSz + gapX * 1.15),
                                  iconSz, iconSz);
            ic.cornerRadius = iconSz * 0.24;
            ic.masksToBounds = YES;
            const CGFloat r = 0.20 + 0.18 * col;
            const CGFloat g = 0.25 + 0.11 * row;
            const CGFloat b = 0.85 - 0.10 * row;
            CGColorRef bg = makeColor(cs, r, g, b, 0.92);
            ic.backgroundColor = bg;
            CGColorRelease(bg);

            // Inner badge highlight
            CALayer *badge = [CALayer layer];
            badge.frame = CGRectMake(iconSz * 0.18, iconSz * 0.18, iconSz * 0.64, iconSz * 0.64);
            badge.cornerRadius = iconSz * 0.16;
            CGColorRef bc = makeColor(cs, 1.0, 1.0, 1.0, 0.28);
            badge.backgroundColor = bc;
            CGColorRelease(bc);
            [ic addSublayer:badge];

            [root addSublayer:ic];
            sh.icons.push_back(ic);
        }
    }

    // 3 translucent SpringBoard widget / dock cards with borders & corner masks
    for (int i = 0; i < 3; ++i) {
        CALayer *card = [CALayer layer];
        card.frame = CGRectMake(w * 0.06, h * (0.64 + i * 0.11), w * 0.88, h * 0.095);
        card.cornerRadius = 42.0;
        card.masksToBounds = YES;
        card.borderWidth = 3.0;
        CGColorRef cbg = makeColor(cs, 0.95, 0.97, 1.0, 0.22 + 0.06 * i);
        CGColorRef cbd = makeColor(cs, 1.0, 1.0, 1.0, 0.45);
        card.backgroundColor = cbg;
        card.borderColor = cbd;
        CGColorRelease(cbg); CGColorRelease(cbd);
        [root addSublayer:card];
        sh.cards.push_back(card);
    }

    // Vector CAShapeLayer ring overlay
    CAShapeLayer *ring = [CAShapeLayer layer];
    ring.frame = CGRectMake(w * 0.25, h * 0.02, w * 0.50, h * 0.055);
    CGMutablePathRef path = CGPathCreateMutable();
    CGPathAddRoundedRect(path, nullptr, CGRectMake(8, 8, w * 0.50 - 16, h * 0.055 - 16), 28, 28);
    ring.path = path;
    CGPathRelease(path);
    CGColorRef fill = makeColor(cs, 0.05, 0.06, 0.09, 0.88);
    CGColorRef stroke = makeColor(cs, 0.35, 0.85, 1.0, 0.95);
    ring.fillColor = fill;
    ring.strokeColor = stroke;
    ring.lineWidth = 4.0;
    CGColorRelease(fill); CGColorRelease(stroke);
    [root addSublayer:ring];

    sh.root = root;
    return sh;
}

struct RunResult {
    bool ok = false;
    double firstFrameMs = 0.0;
    double p50Ms = 0.0;
    double p95Ms = 0.0;
    double p99Ms = 0.0;
    double maxMs = 0.0;
    double meanMs = 0.0;
    double meanCpuMs = 0.0;
    double meanGpuMs = 0.0;
    double fps = 0.0;
    uint32_t gpuFreqMhz = 0u;
    uint32_t over833Count = 0u;
    std::vector<uint8_t> samplePixels; // 9 probe points RGBA/BGRA
};

static RunResult runQuartzCorePass(const char *tag,
                                   id<MTLDevice> dev,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t warmupFrames,
                                   uint32_t benchFrames,
                                   BOOL testUbwc5Compress) {
    RunResult out{};
    if (!dev) return out;

    id<MTLCommandQueue> q = [dev newCommandQueue];
    if (!q) {
        fprintf(stderr, "[qc-120hz] %s: FAIL newCommandQueue\n", tag);
        return out;
    }

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:width height:height mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
    if (!rt) {
        fprintf(stderr, "[qc-120hz] %s: FAIL RT alloc %ux%u\n", tag, width, height);
        return out;
    }

    id<MTLTexture> ubwcRt = nil;
    if (testUbwc5Compress) {
        MTLTextureDescriptor *ud = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:width height:height mipmapped:NO];
        ud.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        ud.storageMode = MTLStorageModePrivate;
        ud.allowGPUOptimizedContents = YES;
        ubwcRt = [dev newTextureWithDescriptor:ud];
    }

    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    SceneHandles scene = buildSpringBoardScene(width, height, cs);
    NSDictionary *opts = @{
        kCARendererMetalCommandQueue: q,
        kCARendererColorSpace: (__bridge id)cs,
    };
    CARenderer *renderer = [CARenderer rendererWithMTLTexture:rt options:opts];
    if (!renderer) {
        CGColorSpaceRelease(cs);
        fprintf(stderr, "[qc-120hz] %s: FAIL CARenderer creation\n", tag);
        return out;
    }
    renderer.bounds = CGRectMake(0, 0, width, height);
    renderer.layer = scene.root;
    [CATransaction flush];

    const CFTimeInterval baseTime = CACurrentMediaTime();
    const uint32_t totalFrames = warmupFrames + benchFrames;
    std::vector<double> frameMs;
    frameMs.reserve(benchFrames);
    double sumCpuMs = 0.0;
    double sumGpuMs = 0.0;
    uint32_t maxFrameIdx = 0u;
    double maxFrameTotal = 0.0, maxFrameCpu = 0.0, maxFrameGpu = 0.0;

    for (uint32_t f = 0; f < totalFrames; ++f) {
        @autoreleasepool {
            // Animate SpringBoard gesture: smooth scroll + scale spring across icons & cards
            const double phase = static_cast<double>(f) * (2.0 * M_PI / 120.0);
            const CGFloat dy = static_cast<CGFloat>(std::sin(phase) * 48.0);
            const CGFloat sc = static_cast<CGFloat>(1.0 + 0.04 * std::cos(phase));
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            for (size_t i = 0; i < scene.cards.size(); ++i) {
                CATransform3D t = CATransform3DMakeTranslation(0.0, dy * (1.0 + 0.2 * i), 0.0);
                t = CATransform3DScale(t, sc, sc, 1.0);
                scene.cards[i].transform = t;
            }
            for (size_t i = 0; i < scene.icons.size(); ++i) {
                const CGFloat ix = static_cast<CGFloat>(std::sin(phase + i * 0.25) * 14.0);
                scene.icons[i].transform = CATransform3DMakeTranslation(ix, dy * 0.5, 0.0);
            }
            [CATransaction commit];
            [CATransaction flush];

            const uint64_t t0 = mach_absolute_time();
            [renderer beginFrameAtTime:(baseTime + static_cast<CFTimeInterval>(f + 1u) / 120.0) timeStamp:nullptr];
            [renderer addUpdateRect:CGRectMake(0, 0, width, height)];
            if (f == 0) {
                CGRect ub = renderer.updateBounds;
                printf("[qc-120hz] %s frame0 updateBounds=(%.0f,%.0f %.0fx%.0f)\n",
                       tag, ub.origin.x, ub.origin.y, ub.size.width, ub.size.height);
            }
            [renderer render];
            [renderer endFrame];

            // Synchronize GPU completion (and optionally measure A2D UBWC 5.0 scanout compression!)
            id<MTLCommandBuffer> syncCb = [q commandBuffer];
            if (testUbwc5Compress && ubwcRt) {
                id<MTLBlitCommandEncoder> be = [syncCb blitCommandEncoder];
                if ([static_cast<id>(be) respondsToSelector:@selector(a830CompressLinearTexture:toUbwc5Texture:)]) {
                    [static_cast<id>(be) a830CompressLinearTexture:rt toUbwc5Texture:ubwcRt];
                }
                [be endEncoding];
            }
            [syncCb commit];
            const uint64_t tMid = mach_absolute_time();
            [syncCb waitUntilCompleted];
            const uint64_t t1 = mach_absolute_time();

            const double ms = ticksToMs(t1 - t0);
            const double cMs = ticksToMs(tMid - t0);
            const double gMs = ticksToMs(t1 - tMid);
            if (f == 0) out.firstFrameMs = ms;
            if (f >= warmupFrames) {
                frameMs.push_back(ms);
                sumCpuMs += cMs;
                sumGpuMs += gMs;
                if (ms > maxFrameTotal) {
                    maxFrameTotal = ms;
                    maxFrameCpu   = cMs;
                    maxFrameGpu   = gMs;
                    maxFrameIdx   = f - warmupFrames;
                }
                if (ms > 8.333) out.over833Count++;
            }
        }
    }

    // Sample 9 deterministic probe pixels for visual fidelity comparison
    const uint32_t pts[9][2] = {
        { width / 8u, height / 8u },       { width / 2u, height / 8u },       { width * 7u / 8u, height / 8u },
        { width / 4u, height / 3u },       { width / 2u, height / 2u },       { width * 3u / 4u, height / 3u },
        { width / 2u, height * 7u / 10u }, { width / 2u, height * 8u / 10u }, { width / 2u, height / 20u },
    };
    out.samplePixels.resize(9u * 4u, 0u);
    for (int i = 0; i < 9; ++i) {
        [rt getBytes:&out.samplePixels[i * 4]
         bytesPerRow:4u
          fromRegion:MTLRegionMake2D(pts[i][0], pts[i][1], 1, 1)
         mipmapLevel:0];
    }

    CGColorSpaceRelease(cs);

    if ([static_cast<id>(q) respondsToSelector:@selector(a830GpuFreqMhz)]) {
        out.gpuFreqMhz = [static_cast<id>(q) a830GpuFreqMhz];
    }

    if (!frameMs.empty()) {
        double sum = 0.0;
        for (double v : frameMs) sum += v;
        std::sort(frameMs.begin(), frameMs.end());
        auto pct = [&](double p) -> double {
            const size_t idx = std::min<size_t>(frameMs.size() - 1u,
                                                static_cast<size_t>(p * static_cast<double>(frameMs.size() - 1u)));
            return frameMs[idx];
        };
        out.meanMs    = sum / static_cast<double>(frameMs.size());
        out.meanCpuMs = sumCpuMs / static_cast<double>(frameMs.size());
        out.meanGpuMs = sumGpuMs / static_cast<double>(frameMs.size());
        out.p50Ms     = pct(0.50);
        out.p95Ms     = pct(0.95);
        out.p99Ms     = pct(0.99);
        out.maxMs     = frameMs.back();
        out.fps       = (out.meanMs > 0.0) ? (1000.0 / out.meanMs) : 0.0;
        out.ok        = true;
    }

    printf("[qc-120hz] %-24s (%ux%u, %u frames): first=%.2fms | mean=%.2fms (cpu=%.2f gpu=%.2f, %.1f fps, %uMHz) P50=%.2fms P95=%.2fms P99=%.2fms max=%.2fms(f%u c%.2f+g%.2f) >8.33ms=%u/%u\n",
           tag, width, height, benchFrames,
           out.firstFrameMs, out.meanMs, out.meanCpuMs, out.meanGpuMs, out.fps, out.gpuFreqMhz,
           out.p50Ms, out.p95Ms, out.p99Ms, out.maxMs, maxFrameIdx, maxFrameCpu, maxFrameGpu,
           out.over833Count, benchFrames);
    printf("[qc-120hz]   sample BGRA px: ");
    for (int i = 0; i < 9; ++i) {
        const uint8_t *p = &out.samplePixels[i * 4];
        printf("(%u,%u,%u,%u)%s", p[0], p[1], p[2], p[3], (i == 8) ? "\n" : " ");
    }
    return out;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = "/private/var/tmp/A830DirectMetal.bundle";
        uint32_t width = 1206u;
        uint32_t height = 2622u;
        uint32_t warmup = 10u;
        uint32_t frames = 120u;
        BOOL runBaseline = YES;
        BOOL runUbwc5 = YES;
        const char *renderMode = nullptr;

        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--bundle") == 0 && i + 1 < argc) bundlePath = argv[++i];
            else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) width = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0));
            else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) height = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0));
            else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) frames = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0));
            else if (strcmp(argv[i], "--warmup") == 0 && i + 1 < argc) warmup = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0));
            else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) renderMode = argv[++i];
            else if (strcmp(argv[i], "--debug-qc") == 0) setenv("A830_DEBUG_QC", "1", 1);
            else if (strcmp(argv[i], "--profile") == 0) setenv("A830_PROFILE", "1", 1);
            else if (strcmp(argv[i], "--force-gmem-fbf") == 0) setenv("NM_A830_LARGE_LINEAR_FBF_SYSMEM", "0", 1);
            else if (strcmp(argv[i], "--no-baseline") == 0) runBaseline = NO;
            else if (strcmp(argv[i], "--no-ubwc5") == 0) runUbwc5 = NO;
        }
        if (renderMode) {
            setenv("A830_RENDER_MODE", renderMode, 1);
            printf("[qc-120hz] Forced A830_RENDER_MODE=%s\n", renderMode);
        }

        // Disable CA lossless IOSurface compression so linear + explicit UBWC5 paths stay deterministic
        CFPreferencesSetAppValue(CFSTR("CAEnableIOSurfaceCompression"), kCFBooleanFalse,
                                 kCFPreferencesCurrentApplication);

        id<MTLDevice> sysDev = MTLCreateSystemDefaultDevice();
        printf("[qc-120hz] System default Metal device: %s\n", sysDev ? [sysDev.name UTF8String] : "(nil)");

        NSBundle *bundle = [NSBundle bundleWithPath:[NSString stringWithUTF8String:bundlePath]];
        NSError *loadErr = nil;
        if (!bundle || ![bundle loadAndReturnError:&loadErr]) {
            fprintf(stderr, "[qc-120hz] FAIL: load %s: %s\n",
                    bundlePath, loadErr ? [[loadErr description] UTF8String] : "nil");
            return 1;
        }
        Class devCls = [bundle classNamed:@"A830DirectMetalDevice"];
        id<MTLDevice> a830Dev = devCls ? reinterpret_cast<id<MTLDevice>>([[devCls alloc] initWithAcceleratorPort:0u]) : nil;
        if (!a830Dev) {
            fprintf(stderr, "[qc-120hz] FAIL: A830DirectMetalDevice init returned nil\n");
            return 2;
        }
        printf("[qc-120hz] Loaded A830DirectMetal: %s\n", [a830Dev.name UTF8String]);

        if (std::getenv("A830_DEBUG_QC") != nullptr && sysDev && a830Dev) {
            auto dumpCaps = [](const char *n, id<MTLDevice> d) {
                id obj = d;
                NSUInteger prof = [obj respondsToSelector:@selector(featureProfile)] ? ((NSUInteger(*)(id, SEL))objc_msgSend)(obj, @selector(featureProfile)) : 9999;
                NSUInteger lin80 = [d minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatBGRA8Unorm];
                NSUInteger lin115 = [d minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatRGBA16Float];
                NSUInteger devLin = [obj respondsToSelector:@selector(deviceLinearReadOnlyTextureAlignmentBytes)] ? ((NSUInteger(*)(id, SEL))objc_msgSend)(obj, @selector(deviceLinearReadOnlyTextureAlignmentBytes)) : 9999;
                NSUInteger ioLin = [obj respondsToSelector:@selector(iosurfaceReadOnlyTextureAlignmentBytes)] ? ((NSUInteger(*)(id, SEL))objc_msgSend)(obj, @selector(iosurfaceReadOnlyTextureAlignmentBytes)) : 9999;
                NSUInteger rwTex = [d readWriteTextureSupport];
                NSUInteger argBuf = [d argumentBuffersSupport];
                BOOL rog = [d areRasterOrderGroupsSupported];
                BOOL f32 = [d supports32BitFloatFiltering];
                BOOL memless = [obj respondsToSelector:@selector(supportsMemorylessRenderTargets)] ? ((BOOL(*)(id, SEL))objc_msgSend)(obj, @selector(supportsMemorylessRenderTargets)) : NO;
                BOOL s1 = [d supportsTextureSampleCount:1];
                BOOL s4 = [d supportsTextureSampleCount:4];
                printf("[caps] %-16s prof=%lu famA1..8=%d%d%d%d%d%d%d%d famC1..3=%d%d%d rw=%lu arg=%lu rog=%d f32=%d memless=%d sc=%d/%d lin80=%lu lin115=%lu devLin=%lu ioLin=%lu\n",
                       n, (unsigned long)prof,
                       [d supportsFamily:MTLGPUFamilyApple1], [d supportsFamily:MTLGPUFamilyApple2],
                       [d supportsFamily:MTLGPUFamilyApple3], [d supportsFamily:MTLGPUFamilyApple4],
                       [d supportsFamily:MTLGPUFamilyApple5], [d supportsFamily:MTLGPUFamilyApple6],
                       [d supportsFamily:MTLGPUFamilyApple7], [d supportsFamily:MTLGPUFamilyApple8],
                       [d supportsFamily:MTLGPUFamilyCommon1], [d supportsFamily:MTLGPUFamilyCommon2],
                       [d supportsFamily:MTLGPUFamilyCommon3],
                       (unsigned long)rwTex, (unsigned long)argBuf, rog, f32, memless, s1, s4,
                       (unsigned long)lin80, (unsigned long)lin115, (unsigned long)devLin, (unsigned long)ioLin);
            };
            dumpCaps("AnnibaleMetal", sysDev);
            dumpCaps("A830DirectMetal", a830Dev);
            printf("[caps] maxArgBufSamplers: ann=%lu a830=%lu\n",
                   (unsigned long)[sysDev maxArgumentBufferSamplerCount],
                   (unsigned long)[a830Dev maxArgumentBufferSamplerCount]);
            // Print all _MTLDevice init* selectors once for completeness
            Class mtlDevCls = objc_getClass("_MTLDevice");
            if (mtlDevCls) {
                unsigned int mc = 0;
                Method *ml = class_copyMethodList(mtlDevCls, &mc);
                printf("[caps] _MTLDevice init*:");
                for (unsigned int i = 0; i < mc; ++i) {
                    const char *sn = sel_getName(method_getName(ml[i]));
                    if (sn && std::strncmp(sn, "init", 4) == 0) printf(" %s", sn);
                }
                printf("\n");
                free(ml);
            }
        }

        RunResult baseRes{};
        if (runBaseline && sysDev) {
            baseRes = runQuartzCorePass("AnnibaleMetal (Gallium)", sysDev, width, height, warmup, frames, NO);
        }

        RunResult dirRes = runQuartzCorePass("A830DirectMetal", a830Dev, width, height, warmup, frames, NO);
        if (!dirRes.ok) {
            fprintf(stderr, "[qc-120hz] FAIL: A830DirectMetal QuartzCore pass failed\n");
            return 3;
        }

        RunResult ubwcRes{};
        if (runUbwc5) {
            ubwcRes = runQuartzCorePass("A830Direct+UBWC5", a830Dev, width, height, warmup, frames, YES);
        }

        // Verify non-black real QuartzCore rendering & A/B pixel fidelity
        uint32_t nonBlack = 0u;
        for (int i = 0; i < 9; ++i) {
            const uint8_t *p = &dirRes.samplePixels[i * 4];
            if (p[0] > 4 || p[1] > 4 || p[2] > 4) nonBlack++;
        }
        printf("[qc-120hz] Non-black probe points on A830DirectMetal: %u/9\n", nonBlack);

        if (baseRes.ok) {
            uint32_t maxDiff = 0u;
            uint32_t closePts = 0u;
            for (int i = 0; i < 9; ++i) {
                uint32_t ptMax = 0u;
                for (int c = 0; c < 4; ++c) {
                    const uint32_t d = static_cast<uint32_t>(std::abs(
                        static_cast<int>(dirRes.samplePixels[i * 4 + c]) -
                        static_cast<int>(baseRes.samplePixels[i * 4 + c])));
                    if (d > ptMax) ptMax = d;
                    if (d > maxDiff) maxDiff = d;
                }
                if (ptMax <= 12u) closePts++;
            }
            const double speedup = (dirRes.meanMs > 0.0) ? (baseRes.meanMs / dirRes.meanMs) : 0.0;
            printf("[qc-120hz] A/B SUMMARY: AnnibaleMetal mean=%.2fms (%.1f fps) vs A830DirectMetal mean=%.2fms (%.1f fps) => %.2fx speedup! pixelMatch=%u/9 (maxChanDiff=%u)\n",
                   baseRes.meanMs, baseRes.fps, dirRes.meanMs, dirRes.fps, speedup, closePts, maxDiff);
        }

        if (nonBlack < 6u) {
            fprintf(stderr, "[qc-120hz] FAIL: rendered output mostly black (%u/9)\n", nonBlack);
            return 4;
        }
        printf("[qc-120hz] PHASE 4 REAL QUARTZCORE 120HZ BENCHMARK PASS!\n");
        return 0;
    }
}
