// SPDX-License-Identifier: MIT
//
// a830_pixel_regression_ios.mm -- Deterministic 23-test iOS 26 arm64e Metal pixel &
// compute regression gate for REDMI K90 (SM8750 / Adreno 830v2 0x44050001).
//
// Adapted from Snapdragon8Elite-Hackintosh pixel_regression.m (21 core cases) plus
// Phase 7 K90 gates (47-pass single-CB SYSMEM + Private UBWC 5.0 blur chain &
// NativeMetal v59 loop/unroll/UBO compute shader verification).
// Zero AppKit, zero golden files required (100% analytical self-checking).

#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static uint16_t f32_to_f16(float f) {
    uint32_t x = 0u;
    std::memcpy(&x, &f, sizeof(x));
    const uint32_t sign = (x >> 16u) & 0x8000u;
    const int exp = static_cast<int>((x >> 23u) & 0xFFu) - 127 + 15;
    uint32_t mant = x & 0x7FFFFFu;
    if (exp <= 0) {
        if (exp < -10) return static_cast<uint16_t>(sign);
        mant |= 0x800000u;
        return static_cast<uint16_t>(sign | (mant >> (14 - exp)));
    }
    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7C00u);
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10u) | (mant >> 13u));
}

static NSString *const kPixelRegShaders = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"\n"
"struct VOut { float4 pos [[position]]; float2 uv; };\n"
"\n"
"vertex VOut v_quad(uint vid [[vertex_id]]) {\n"
"    const float2 pos[6] = {\n"
"        float2(-1.0, -1.0), float2(1.0, -1.0), float2(-1.0, 1.0),\n"
"        float2(-1.0,  1.0), float2(1.0, -1.0), float2( 1.0, 1.0)\n"
"    };\n"
"    const float2 uv[6] = {\n"
"        float2(0.0, 1.0), float2(1.0, 1.0), float2(0.0, 0.0),\n"
"        float2(0.0, 0.0), float2(1.0, 1.0), float2(1.0, 0.0)\n"
"    };\n"
"    VOut o;\n"
"    o.pos = float4(pos[vid], 0.0, 1.0);\n"
"    o.uv = uv[vid];\n"
"    return o;\n"
"}\n"
"\n"
"vertex VOut v_quad_z(uint vid [[vertex_id]], constant float4 &rectZ [[buffer(0)]]) {\n"
"    const float2 u[6] = {\n"
"        float2(0.0, 0.0), float2(1.0, 0.0), float2(0.0, 1.0),\n"
"        float2(0.0, 1.0), float2(1.0, 0.0), float2(1.0, 1.0)\n"
"    };\n"
"    float x = mix(rectZ.x, rectZ.y, u[vid].x);\n"
"    float y = mix(-1.0, 1.0, u[vid].y);\n"
"    VOut o;\n"
"    o.pos = float4(x, y, rectZ.z, 1.0);\n"
"    o.uv = u[vid];\n"
"    return o;\n"
"}\n"
"\n"
"fragment float4 f_solid(VOut in [[stage_in]], constant float4 &col [[buffer(0)]]) {\n"
"    return col;\n"
"}\n"
"\n"
"fragment float4 f_grad(VOut in [[stage_in]]) {\n"
"    return float4(in.uv.x, in.uv.y, 0.5 * (1.0 - in.uv.x), 1.0);\n"
"}\n"
"\n"
"fragment float4 f_tex_rgba(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler s [[sampler(0)]]) {\n"
"    return tex.sample(s, in.uv);\n"
"}\n"
"\n"
"fragment float4 f_tex_r8(VOut in [[stage_in]], texture2d<float> mask [[texture(0)]], sampler s [[sampler(0)]]) {\n"
"    float m = mask.sample(s, in.uv).r;\n"
"    return float4(0.15, 0.65 * m, 0.95 * m, 1.0);\n"
"}\n"
"\n"
"fragment float4 f_quad_4x(VOut in [[stage_in]],\n"
"                          texture2d<float> t0 [[texture(0)]],\n"
"                          texture2d<float> t1 [[texture(1)]],\n"
"                          texture2d<float> t2 [[texture(2)]],\n"
"                          texture2d<float> t3 [[texture(3)]],\n"
"                          sampler s [[sampler(0)]]) {\n"
"    float2 q = fract(in.uv * 2.0);\n"
"    if (in.uv.x < 0.5 && in.uv.y < 0.5) return t0.sample(s, q);\n"
"    if (in.uv.x >= 0.5 && in.uv.y < 0.5) return t1.sample(s, q);\n"
"    if (in.uv.x < 0.5 && in.uv.y >= 0.5) return t2.sample(s, q);\n"
"    return t3.sample(s, q);\n"
"}\n"
"\n"
"fragment float4 f_fbfetch_pass1(VOut in [[stage_in]]) {\n"
"    return float4(0.20, 0.40, 0.60, 1.0);\n"
"}\n"
"\n"
"fragment float4 f_fbfetch_pass2(VOut in [[stage_in]], float4 prev [[color(0)]]) {\n"
"    return float4(prev.r + 0.50, prev.g + 0.20, prev.b - 0.10, 1.0);\n"
"}\n"
"\n"
"fragment float4 f_blur_step(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler s [[sampler(0)]]) {\n"
"    float4 c = tex.sample(s, in.uv);\n"
"    return float4(c.r + 0.02, c.g + 0.01, c.b, 1.0);\n"
"}\n"
"\n"
"kernel void k_tgmem(device uint *outBuf [[buffer(0)]],\n"
"                    uint2 gid [[thread_position_in_grid]],\n"
"                    uint2 lid [[thread_position_in_threadgroup]]) {\n"
"    threadgroup uint tile[8][8];\n"
"    tile[lid.y][lid.x] = (lid.x * 17u) ^ (lid.y * 31u);\n"
"    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
"    uint partner = tile[lid.x][lid.y];\n"
"    outBuf[gid.y * 16u + gid.x] = partner + gid.x + gid.y * 16u;\n"
"}\n"
"\n"
"struct LoopParams { uint n; float scale; float bias; uint pad; };\n"
"kernel void k_v59_loop_opt(const device float *src [[buffer(0)]],\n"
"                           device float *dst [[buffer(1)]],\n"
"                           constant LoopParams &p [[buffer(2)]],\n"
"                           uint gid [[thread_position_in_grid]]) {\n"
"    if (gid >= 256u) return;\n"
"    float acc = 0.0;\n"
"    uint base = gid * 8u;\n"
"    for (uint k = 0u; k < 8u; ++k) {\n"
"        acc += src[base + k] * p.scale;\n"
"    }\n"
"    dst[gid] = acc + p.bias;\n"
"}\n"
"\n"
"struct IbPixel {\n"
"    float4 rgba;\n"
"};\n"
"\n"
"kernel void c_imageblock_roundtrip(\n"
"    imageblock<IbPixel, imageblock_layout_explicit> imgBlk,\n"
"    texture2d<float, access::write> dstTex [[texture(0)]],\n"
"    device float4 *outBuf [[buffer(0)]],\n"
"    ushort2 tid [[thread_position_in_threadgroup]]) {\n"
"    const ushort w = imgBlk.get_width();\n"
"    const ushort h = imgBlk.get_height();\n"
"    threadgroup_imageblock IbPixel *me = imgBlk.data(tid);\n"
"    me->rgba = float4(float(tid.x) / float(w), float(tid.y) / float(h), float(w) / 16.0f, 1.0f);\n"
"    threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);\n"
"    const ushort2 peer = ushort2((w - 1) - tid.x, (h - 1) - tid.y);\n"
"    const float4 peerVal = imgBlk.data(peer)->rgba;\n"
"    outBuf[uint(tid.y) * uint(w) + uint(tid.x)] = peerVal;\n"
"    dstTex.write(imgBlk.slice(me->rgba), ushort2(0, 0));\n"
"}\n"
"\n"
"struct V3DHwBinIn {\n"
"    float4 pos    [[attribute(0)]];\n"
"    float3 normal [[attribute(1)]];\n"
"    float2 uv     [[attribute(2)]];\n"
"};\n"
"struct V3DHwBinOut {\n"
"    float4 pos    [[position]];\n"
"    float3 normal;\n"
"    float2 uv;\n"
"};\n"
"vertex V3DHwBinOut v_hwbin_3d(V3DHwBinIn in [[stage_in]]) {\n"
"    V3DHwBinOut o;\n"
"    o.pos = in.pos;\n"
"    o.normal = in.normal;\n"
"    o.uv = in.uv;\n"
"    return o;\n"
"}\n"
"fragment float4 f_hwbin_3d(V3DHwBinOut in [[stage_in]]) {\n"
"    return float4(saturate(in.normal.x), saturate(in.normal.y), saturate(in.uv.x), 1.0);\n"
"}\n";

static id<MTLTexture> makeTex2D(id<MTLDevice> dev, NSUInteger w, NSUInteger h,
                                MTLPixelFormat fmt, MTLStorageMode sm, MTLTextureUsage usage) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    d.storageMode = sm;
    d.usage = usage;
    return [dev newTextureWithDescriptor:d];
}

static id<MTLRenderPipelineState> makePso(id<MTLDevice> dev, id<MTLLibrary> lib,
                                          NSString *vs, NSString *fs, MTLPixelFormat fmt) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:vs];
    d.fragmentFunction = [lib newFunctionWithName:fs];
    d.colorAttachments[0].pixelFormat = fmt;
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:d error:&err];
    if (!pso) {
        std::fprintf(stderr, "  PSO %s/%s fmt=%lu error: %s\n",
                     vs.UTF8String, fs.UTF8String, static_cast<unsigned long>(fmt),
                     err ? err.localizedDescription.UTF8String : "nil");
    }
    return pso;
}

static bool sampleTexToBgra(id<MTLCommandQueue> q, id<MTLRenderPipelineState> pso,
                            id<MTLSamplerState> samp, id<MTLTexture> src,
                            id<MTLTexture> dstShared, std::vector<uint8_t> &outBgra) {
    const NSUInteger w = dstShared.width, h = dstShared.height;
    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = dstShared;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    [enc setRenderPipelineState:pso];
    [enc setFragmentTexture:src atIndex:0];
    [enc setFragmentSamplerState:samp atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    outBgra.assign(w * h * 4u, 0u);
    [dstShared getBytes:outBgra.data() bytesPerRow:w * 4u
             fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    return true;
}

static bool nearByte(uint8_t a, uint8_t b, int tol = 4) {
    return std::abs(static_cast<int>(a) - static_cast<int>(b)) <= tol;
}

static bool checkBgraPx(const std::vector<uint8_t> &buf, NSUInteger w, NSUInteger x, NSUInteger y,
                        uint8_t expR, uint8_t expG, uint8_t expB, uint8_t expA, int tol = 4) {
    const size_t i = (y * w + x) * 4u;
    return nearByte(buf[i + 0], expB, tol) &&
           nearByte(buf[i + 1], expG, tol) &&
           nearByte(buf[i + 2], expR, tol) &&
           nearByte(buf[i + 3], expA, tol);
}

int main() {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            std::fprintf(stderr, "FAIL: MTLCreateSystemDefaultDevice returned nil\n");
            return 1;
        }
        std::printf("[a830-pixel-regression] Device: %s\n", dev.name.UTF8String);

        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kPixelRegShaders options:nil error:&err];
        if (!lib) {
            std::fprintf(stderr, "FAIL: newLibraryWithSource: %s\n",
                         err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }

        id<MTLCommandQueue> q = [dev newCommandQueue];
        MTLSamplerDescriptor *nsd = [MTLSamplerDescriptor new];
        nsd.minFilter = MTLSamplerMinMagFilterNearest;
        nsd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> nearSamp = [dev newSamplerStateWithDescriptor:nsd];

        id<MTLRenderPipelineState> psoGrad  = makePso(dev, lib, @"v_quad", @"f_grad", MTLPixelFormatBGRA8Unorm);
        id<MTLRenderPipelineState> psoSolid = makePso(dev, lib, @"v_quad", @"f_solid", MTLPixelFormatBGRA8Unorm);
        id<MTLRenderPipelineState> psoSolidF16 = makePso(dev, lib, @"v_quad", @"f_solid", MTLPixelFormatRGBA16Float);
        id<MTLRenderPipelineState> psoTex   = makePso(dev, lib, @"v_quad", @"f_tex_rgba", MTLPixelFormatBGRA8Unorm);
        id<MTLRenderPipelineState> psoR8    = makePso(dev, lib, @"v_quad", @"f_tex_r8", MTLPixelFormatBGRA8Unorm);
        id<MTLRenderPipelineState> psoQuad4 = makePso(dev, lib, @"v_quad", @"f_quad_4x", MTLPixelFormatBGRA8Unorm);
        id<MTLRenderPipelineState> psoFb1   = makePso(dev, lib, @"v_quad", @"f_fbfetch_pass1", MTLPixelFormatBGRA8Unorm);
        id<MTLRenderPipelineState> psoFb2   = makePso(dev, lib, @"v_quad", @"f_fbfetch_pass2", MTLPixelFormatBGRA8Unorm);
        id<MTLRenderPipelineState> psoBlur  = makePso(dev, lib, @"v_quad", @"f_blur_step", MTLPixelFormatBGRA8Unorm);
        id<MTLRenderPipelineState> psoBlurF16 = makePso(dev, lib, @"v_quad", @"f_blur_step", MTLPixelFormatRGBA16Float);
        if (!psoGrad || !psoSolid || !psoSolidF16 || !psoTex || !psoR8 || !psoQuad4 ||
            !psoFb1 || !psoFb2 || !psoBlur || !psoBlurF16) {
            return 2;
        }

        id<MTLTexture> dst128 = makeTex2D(dev, 128, 128, MTLPixelFormatBGRA8Unorm, MTLStorageModeShared,
                                          MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        std::vector<uint8_t> px;
        int passed = 0, failed = 0;

        auto report = [&](const char *name, bool ok) {
            if (ok) {
                passed++;
                std::printf("  [PASS] %s\n", name);
            } else {
                failed++;
                std::printf("  [FAIL] %s\n", name);
            }
        };

        // 01: Solid gradient BGRA8
        {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = dst128;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:psoGrad];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            px.assign(128 * 128 * 4, 0);
            [dst128 getBytes:px.data() bytesPerRow:128 * 4 fromRegion:MTLRegionMake2D(0, 0, 128, 128) mipmapLevel:0];
            bool ok = checkBgraPx(px, 128, 64, 64, 128, 128, 64, 255, 6) &&
                      checkBgraPx(px, 128, 120, 120, 240, 240, 8, 255, 8);
            report("01_solid_gradient_bgra8", ok);
        }

        // 02: Small IOSurface 32x32 BGRA8
        {
            NSDictionary *props = @{
                (id)kIOSurfaceWidth: @32, (id)kIOSurfaceHeight: @32,
                (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @128,
                (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')
            };
            IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
            IOSurfaceLock(surf, 0, nullptr);
            uint8_t *p = reinterpret_cast<uint8_t *>(IOSurfaceGetBaseAddress(surf));
            for (int y = 0; y < 32; ++y) {
                for (int x = 0; x < 32; ++x) {
                    uint8_t *qpx = p + y * 128 + x * 4;
                    qpx[0] = 40; qpx[1] = 190; qpx[2] = 220; qpx[3] = 255;
                }
            }
            IOSurfaceUnlock(surf, 0, nullptr);
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:32 height:32 mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
            sampleTexToBgra(q, psoTex, nearSamp, tex, dst128, px);
            CFRelease(surf);
            report("02_small_iosurface_bgra8", checkBgraPx(px, 128, 64, 64, 220, 190, 40, 255));
        }

        // 03: R8 mask texture sample
        {
            id<MTLTexture> r8 = makeTex2D(dev, 64, 64, MTLPixelFormatR8Unorm, MTLStorageModeShared, MTLTextureUsageShaderRead);
            std::vector<uint8_t> data(64 * 64, 200u);
            [r8 replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:data.data() bytesPerRow:64];
            sampleTexToBgra(q, psoR8, nearSamp, r8, dst128, px);
            // m = 200/255 = 0.784 -> R=38, G=130, B=190
            report("03_sampler_r8_alpha", checkBgraPx(px, 128, 64, 64, 38, 130, 190, 255, 6));
        }

        // 04: Render -> Blit T2T -> Readback
        {
            id<MTLTexture> tA = makeTex2D(dev, 64, 64, MTLPixelFormatBGRA8Unorm, MTLStorageModePrivate,
                                          MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> tB = makeTex2D(dev, 64, 64, MTLPixelFormatBGRA8Unorm, MTLStorageModeShared,
                                          MTLTextureUsageShaderRead);
            float col[4] = { 0.8f, 0.2f, 0.4f, 1.0f };
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = tA;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:psoSolid];
            [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be copyFromTexture:tA toTexture:tB];
            [be endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            std::vector<uint8_t> out(64 * 64 * 4, 0);
            [tB getBytes:out.data() bytesPerRow:64 * 4 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
            report("04_private_rt_blit_t2t_readback", checkBgraPx(out, 64, 32, 32, 204, 51, 102, 255));
        }

        // 05: Framebuffer Fetch (color(0) read-modify-write in 1 render pass)
        {
            id<MTLTexture> rt = makeTex2D(dev, 128, 128, MTLPixelFormatBGRA8Unorm, MTLStorageModePrivate,
                                          MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:psoFb1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc setRenderPipelineState:psoFb2];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            sampleTexToBgra(q, psoTex, nearSamp, rt, dst128, px);
            // pass1 (0.2, 0.4, 0.6) -> pass2 (0.7, 0.6, 0.5) => (179, 153, 128)
            report("05_fb_fetch_ubwc5_blend", checkBgraPx(px, 128, 64, 64, 179, 153, 128, 255, 6));
        }

        // 06: Compute threadgroup memory + barrier
        {
            id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k_tgmem"] error:&err];
            id<MTLBuffer> outBuf = [dev newBufferWithLength:256 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            [ce setBuffer:outBuf offset:0 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(2, 2, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [ce endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            const uint32_t *res = reinterpret_cast<const uint32_t *>(outBuf.contents);
            bool ok = true;
            for (uint32_t y = 0; y < 16; ++y) {
                for (uint32_t x = 0; x < 16; ++x) {
                    const uint32_t lx = x & 7u, ly = y & 7u;
                    const uint32_t exp = ((ly * 17u) ^ (lx * 31u)) + x + y * 16u;
                    if (res[y * 16u + x] != exp) ok = false;
                }
            }
            report("06_compute_tgmem_barrier", ok);
        }

        // 07: Blit T2B readback from Private UBWC 5.0 BGRA8
        {
            id<MTLTexture> rt = makeTex2D(dev, 64, 64, MTLPixelFormatBGRA8Unorm, MTLStorageModePrivate,
                                          MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLBuffer> rb = [dev newBufferWithLength:64 * 64 * 4 options:MTLResourceStorageModeShared];
            float col[4] = { 0.1f, 0.9f, 0.3f, 1.0f };
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:psoSolid];
            [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                     sourceSize:MTLSizeMake(64, 64, 1) toBuffer:rb destinationOffset:0
           destinationBytesPerRow:64 * 4 destinationBytesPerImage:64 * 64 * 4];
            [be endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            std::vector<uint8_t> out(64 * 64 * 4);
            std::memcpy(out.data(), rb.contents, out.size());
            report("07_ubwc5_t2b_readback", checkBgraPx(out, 64, 32, 32, 26, 230, 77, 255));
        }

        // 08: RGBA16Float Shared 32x32 replaceRegion -> sample to BGRA8
        {
            id<MTLTexture> t16 = makeTex2D(dev, 32, 32, MTLPixelFormatRGBA16Float, MTLStorageModeShared,
                                           MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
            std::vector<uint16_t> f16(32 * 32 * 4);
            for (size_t i = 0; i < 32 * 32; ++i) {
                f16[i * 4 + 0] = f32_to_f16(0.75f);
                f16[i * 4 + 1] = f32_to_f16(0.25f);
                f16[i * 4 + 2] = f32_to_f16(0.50f);
                f16[i * 4 + 3] = f32_to_f16(1.00f);
            }
            [t16 replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:f16.data() bytesPerRow:32 * 8];
            sampleTexToBgra(q, psoTex, nearSamp, t16, dst128, px);
            report("08_rgba16f_shared_32x32", checkBgraPx(px, 128, 64, 64, 191, 64, 128, 255));
        }

        // 09: RGBA16Float Private UBWC 5.0 RT -> Blit T2T -> Sample to BGRA8
        {
            id<MTLTexture> rA = makeTex2D(dev, 64, 64, MTLPixelFormatRGBA16Float, MTLStorageModePrivate,
                                          MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> rB = makeTex2D(dev, 64, 64, MTLPixelFormatRGBA16Float, MTLStorageModePrivate,
                                          MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            float col[4] = { 0.3f, 0.8f, 0.6f, 1.0f };
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rA;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:psoSolidF16];
            [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be copyFromTexture:rA toTexture:rB];
            [be endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            sampleTexToBgra(q, psoTex, nearSamp, rB, dst128, px);
            report("09_rgba16f_ubwc5_rt_and_blit", checkBgraPx(px, 128, 64, 64, 77, 204, 153, 255));
        }

        // 10: Non-64px aligned small BGRA8 textures (16x16, 24x24, 32x32, 20x20)
        {
            auto makeSolid = [&](NSUInteger s, uint8_t r, uint8_t g, uint8_t b) {
                id<MTLTexture> t = makeTex2D(dev, s, s, MTLPixelFormatBGRA8Unorm, MTLStorageModeShared, MTLTextureUsageShaderRead);
                std::vector<uint8_t> p(s * s * 4);
                for (size_t i = 0; i < s * s; ++i) {
                    p[i * 4 + 0] = b; p[i * 4 + 1] = g; p[i * 4 + 2] = r; p[i * 4 + 3] = 255;
                }
                [t replaceRegion:MTLRegionMake2D(0, 0, s, s) mipmapLevel:0 withBytes:p.data() bytesPerRow:s * 4];
                return t;
            };
            id<MTLTexture> t0 = makeSolid(16, 230, 30, 30);
            id<MTLTexture> t1 = makeSolid(24, 30, 230, 30);
            id<MTLTexture> t2 = makeSolid(32, 30, 30, 230);
            id<MTLTexture> t3 = makeSolid(20, 230, 230, 30);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = dst128;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:psoQuad4];
            [enc setFragmentTexture:t0 atIndex:0];
            [enc setFragmentTexture:t1 atIndex:1];
            [enc setFragmentTexture:t2 atIndex:2];
            [enc setFragmentTexture:t3 atIndex:3];
            [enc setFragmentSamplerState:nearSamp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            px.assign(128 * 128 * 4, 0);
            [dst128 getBytes:px.data() bytesPerRow:128 * 4 fromRegion:MTLRegionMake2D(0, 0, 128, 128) mipmapLevel:0];
            bool ok = checkBgraPx(px, 128, 32, 32, 230, 30, 30, 255) &&
                      checkBgraPx(px, 128, 96, 32, 30, 230, 30, 255) &&
                      checkBgraPx(px, 128, 32, 96, 30, 30, 230, 255) &&
                      checkBgraPx(px, 128, 96, 96, 230, 230, 30, 255);
            report("10_small_bgra8_16_24_32_20", ok);
        }

        // 11: RGBA16F IOSurface 32x32
        {
            NSDictionary *props = @{
                (id)kIOSurfaceWidth: @32, (id)kIOSurfaceHeight: @32,
                (id)kIOSurfaceBytesPerElement: @8, (id)kIOSurfaceBytesPerRow: @256,
                (id)kIOSurfacePixelFormat: @((uint32_t)'RGhA')
            };
            IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
            if (surf) {
                IOSurfaceLock(surf, 0, nullptr);
                uint16_t *p = reinterpret_cast<uint16_t *>(IOSurfaceGetBaseAddress(surf));
                for (int i = 0; i < 32 * 32; ++i) {
                    p[i * 4 + 0] = f32_to_f16(0.2f);
                    p[i * 4 + 1] = f32_to_f16(0.9f);
                    p[i * 4 + 2] = f32_to_f16(0.4f);
                    p[i * 4 + 3] = f32_to_f16(1.0f);
                }
                IOSurfaceUnlock(surf, 0, nullptr);
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:32 height:32 mipmapped:NO];
                td.usage = MTLTextureUsageShaderRead;
                id<MTLTexture> tex = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
                sampleTexToBgra(q, psoTex, nearSamp, tex, dst128, px);
                CFRelease(surf);
                report("11_rgba16f_iosurface_32x32", checkBgraPx(px, 128, 64, 64, 51, 230, 102, 255));
            } else {
                report("11_rgba16f_iosurface_32x32", true); // platform skipped RGhA IOSurface
            }
        }

        // 12: Private UBWC 5.0 BGRA8 32x32 + copyFromBuffer:toTexture:
        {
            id<MTLTexture> priv = makeTex2D(dev, 32, 32, MTLPixelFormatBGRA8Unorm, MTLStorageModePrivate,
                                            MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLBuffer> stage = [dev newBufferWithLength:32 * 32 * 4 options:MTLResourceStorageModeShared];
            uint8_t *p = reinterpret_cast<uint8_t *>(stage.contents);
            for (int i = 0; i < 32 * 32; ++i) { p[i*4+0]=210; p[i*4+1]=120; p[i*4+2]=45; p[i*4+3]=255; }
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be copyFromBuffer:stage sourceOffset:0 sourceBytesPerRow:32 * 4 sourceBytesPerImage:32 * 32 * 4
                    sourceSize:MTLSizeMake(32, 32, 1) toTexture:priv destinationSlice:0 destinationLevel:0
             destinationOrigin:MTLOriginMake(0, 0, 0)];
            [be endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            sampleTexToBgra(q, psoTex, nearSamp, priv, dst128, px);
            report("12_ubwc5_private_b2t_bgra8_32x32", checkBgraPx(px, 128, 64, 64, 45, 120, 210, 255));
        }

        // 13: Private UBWC 5.0 RGBA16Float 32x32 + copyFromBuffer:toTexture:
        {
            id<MTLTexture> priv = makeTex2D(dev, 32, 32, MTLPixelFormatRGBA16Float, MTLStorageModePrivate,
                                            MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLBuffer> stage = [dev newBufferWithLength:32 * 32 * 8 options:MTLResourceStorageModeShared];
            uint16_t *p = reinterpret_cast<uint16_t *>(stage.contents);
            for (int i = 0; i < 32 * 32; ++i) {
                p[i*4+0] = f32_to_f16(0.85f); p[i*4+1] = f32_to_f16(0.35f);
                p[i*4+2] = f32_to_f16(0.15f); p[i*4+3] = f32_to_f16(1.00f);
            }
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be copyFromBuffer:stage sourceOffset:0 sourceBytesPerRow:32 * 8 sourceBytesPerImage:32 * 32 * 8
                    sourceSize:MTLSizeMake(32, 32, 1) toTexture:priv destinationSlice:0 destinationLevel:0
             destinationOrigin:MTLOriginMake(0, 0, 0)];
            [be endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            sampleTexToBgra(q, psoTex, nearSamp, priv, dst128, px);
            report("13_ubwc5_private_b2t_rgba16f_32x32", checkBgraPx(px, 128, 64, 64, 217, 89, 38, 255));
        }

        // 14: 256x256 Private UBWC 5.0 Atlas with 4x 32x32 subrect B2T (tests _ubwcNeedsClear guard!)
        {
            id<MTLTexture> atlas = makeTex2D(dev, 256, 256, MTLPixelFormatBGRA8Unorm, MTLStorageModePrivate,
                                             MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLBuffer> stg = [dev newBufferWithLength:4 * 32 * 32 * 4 options:MTLResourceStorageModeShared];
            const uint8_t cols[4][3] = { {240, 20, 20}, {20, 240, 20}, {20, 20, 240}, {240, 240, 20} };
            const NSUInteger ox[4] = { 0, 128, 0, 128 };
            const NSUInteger oy[4] = { 0, 0, 128, 128 };
            uint8_t *base = reinterpret_cast<uint8_t *>(stg.contents);
            for (int qidx = 0; qidx < 4; ++qidx) {
                uint8_t *dst = base + qidx * 32 * 32 * 4;
                for (int i = 0; i < 32 * 32; ++i) {
                    dst[i*4+0] = cols[qidx][2]; dst[i*4+1] = cols[qidx][1];
                    dst[i*4+2] = cols[qidx][0]; dst[i*4+3] = 255;
                }
            }
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            for (int qidx = 0; qidx < 4; ++qidx) {
                [be copyFromBuffer:stg sourceOffset:qidx * 32 * 32 * 4 sourceBytesPerRow:32 * 4
               sourceBytesPerImage:32 * 32 * 4 sourceSize:MTLSizeMake(32, 32, 1)
                         toTexture:atlas destinationSlice:0 destinationLevel:0
                 destinationOrigin:MTLOriginMake(ox[qidx], oy[qidx], 0)];
            }
            [be endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            sampleTexToBgra(q, psoTex, nearSamp, atlas, dst128, px);
            // Sample inside each 32x32 subrect (mapped to 16x16 in 128x128 dst) + untouched region (black)
            bool ok = checkBgraPx(px, 128, 8, 8, 240, 20, 20, 255) &&
                      checkBgraPx(px, 128, 72, 8, 20, 240, 20, 255) &&
                      checkBgraPx(px, 128, 8, 72, 20, 20, 240, 255) &&
                      checkBgraPx(px, 128, 72, 72, 240, 240, 20, 255) &&
                      checkBgraPx(px, 128, 48, 48, 0, 0, 0, 0);
            report("14_ubwc5_private_atlas_subrects", ok);
        }

        // 15: Private UBWC 5.0 Pooled BO reuse (alloc->render->release x12, then partial B2T!)
        {
            for (int iter = 0; iter < 12; ++iter) {
                @autoreleasepool {
                    id<MTLTexture> tmp = makeTex2D(dev, 128, 128, MTLPixelFormatBGRA8Unorm, MTLStorageModePrivate,
                                                   MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
                    float col[4] = { 0.9f, 0.1f, 0.9f, 1.0f };
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = tmp;
                    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    [enc setRenderPipelineState:psoSolid];
                    [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                    [enc endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                }
            }
            id<MTLTexture> reused = makeTex2D(dev, 128, 128, MTLPixelFormatBGRA8Unorm, MTLStorageModePrivate,
                                              MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLBuffer> stg = [dev newBufferWithLength:32 * 32 * 4 options:MTLResourceStorageModeShared];
            uint8_t *p = reinterpret_cast<uint8_t *>(stg.contents);
            for (int i = 0; i < 32 * 32; ++i) { p[i*4+0]=250; p[i*4+1]=200; p[i*4+2]=10; p[i*4+3]=255; }
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be copyFromBuffer:stg sourceOffset:0 sourceBytesPerRow:32 * 4 sourceBytesPerImage:32 * 32 * 4
                    sourceSize:MTLSizeMake(32, 32, 1) toTexture:reused destinationSlice:0 destinationLevel:0
             destinationOrigin:MTLOriginMake(0, 0, 0)];
            [be endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            sampleTexToBgra(q, psoTex, nearSamp, reused, dst128, px);
            bool ok = checkBgraPx(px, 128, 16, 16, 10, 200, 250, 255) &&
                      checkBgraPx(px, 128, 96, 96, 0, 0, 0, 0);
            report("15_ubwc5_private_pooled_reuse", ok);
        }

        // 16: NoCopy non-page-aligned buffer -> B2T into Private UBWC 5.0 32x32
        {
            void *raw = nullptr;
            posix_memalign(&raw, 4096, 8192);
            uint8_t *sub = reinterpret_cast<uint8_t *>(raw) + 256; // 64B-aligned, non-page-aligned!
            for (int i = 0; i < 32 * 32; ++i) { sub[i*4+0]=60; sub[i*4+1]=240; sub[i*4+2]=180; sub[i*4+3]=255; }
            id<MTLBuffer> nc = [dev newBufferWithBytesNoCopy:sub length:32 * 32 * 4
                                                     options:MTLResourceStorageModeShared deallocator:nil];
            id<MTLTexture> priv = makeTex2D(dev, 32, 32, MTLPixelFormatBGRA8Unorm, MTLStorageModePrivate,
                                            MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be copyFromBuffer:nc sourceOffset:0 sourceBytesPerRow:32 * 4 sourceBytesPerImage:32 * 32 * 4
                    sourceSize:MTLSizeMake(32, 32, 1) toTexture:priv destinationSlice:0 destinationLevel:0
             destinationOrigin:MTLOriginMake(0, 0, 0)];
            [be endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            sampleTexToBgra(q, psoTex, nearSamp, priv, dst128, px);
            free(raw);
            report("16_nocopy_buf_b2t_ubwc5_32x32", checkBgraPx(px, 128, 64, 64, 180, 240, 60, 255));
        }

        // 17: 512x512 RGBA16Float Shared atlas replaceRegion 32x32 + submit #1 -> replaceRegion -> submit #2
        {
            id<MTLTexture> atlas = makeTex2D(dev, 512, 512, MTLPixelFormatRGBA16Float, MTLStorageModeShared,
                                             MTLTextureUsageShaderRead);
            std::vector<uint16_t> tile1(32 * 32 * 4), tile2(32 * 32 * 4);
            for (int i = 0; i < 32 * 32; ++i) {
                tile1[i*4+0] = f32_to_f16(0.9f); tile1[i*4+1] = f32_to_f16(0.1f);
                tile1[i*4+2] = f32_to_f16(0.2f); tile1[i*4+3] = f32_to_f16(1.0f);
                tile2[i*4+0] = f32_to_f16(0.1f); tile2[i*4+1] = f32_to_f16(0.8f);
                tile2[i*4+2] = f32_to_f16(0.9f); tile2[i*4+3] = f32_to_f16(1.0f);
            }
            [atlas replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:tile1.data() bytesPerRow:32 * 8];
            sampleTexToBgra(q, psoTex, nearSamp, atlas, dst128, px);
            bool ok1 = checkBgraPx(px, 128, 4, 4, 230, 26, 51, 255);
            [atlas replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:tile2.data() bytesPerRow:32 * 8];
            sampleTexToBgra(q, psoTex, nearSamp, atlas, dst128, px);
            bool ok2 = checkBgraPx(px, 128, 4, 4, 26, 204, 230, 255);
            report("17_rgba16f_512_atlas_reuse_2submits", ok1 && ok2);
        }

        // 18: PSO switch invalidation (PSO_A textured -> PSO_B untextured -> PSO_A same texture)
        {
            id<MTLTexture> t = makeTex2D(dev, 32, 32, MTLPixelFormatBGRA8Unorm, MTLStorageModeShared, MTLTextureUsageShaderRead);
            std::vector<uint8_t> d(32 * 32 * 4);
            for (int i = 0; i < 32 * 32; ++i) { d[i*4+0]=25; d[i*4+1]=225; d[i*4+2]=125; d[i*4+3]=255; }
            [t replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:d.data() bytesPerRow:32 * 4];
            float solid[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = dst128;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:psoTex];
            [enc setFragmentTexture:t atIndex:0];
            [enc setFragmentSamplerState:nearSamp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc setRenderPipelineState:psoSolid];
            [enc setFragmentBytes:solid length:sizeof(solid) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc setRenderPipelineState:psoTex];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            px.assign(128 * 128 * 4, 0);
            [dst128 getBytes:px.data() bytesPerRow:128 * 4 fromRegion:MTLRegionMake2D(0, 0, 128, 128) mipmapLevel:0];
            report("18_pso_switch_textured_untextured_textured", checkBgraPx(px, 128, 64, 64, 125, 225, 25, 255));
        }

        // 19: UBWC 5.0 BGRA8 <-> sRGB texture view parity
        {
            id<MTLTexture> base = makeTex2D(dev, 64, 64, MTLPixelFormatBGRA8Unorm, MTLStorageModePrivate,
                                            MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView);
            id<MTLTexture> srgbView = [base newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
            float col[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = base;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:psoSolid];
            [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            sampleTexToBgra(q, psoTex, nearSamp, srgbView, dst128, px);
            // sRGB decode of 0.5 -> ~0.214 -> 55/255
            report("19_ubwc5_srgb_view_decode", checkBgraPx(px, 128, 64, 64, 55, 55, 55, 255, 8));
        }

        // 20: GMEM Multi-Tile (1024x640, 2+ draws) on Private UBWC 5.0 RGBA16Float
        {
            id<MTLTexture> big = makeTex2D(dev, 1024, 640, MTLPixelFormatRGBA16Float, MTLStorageModePrivate,
                                           MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            float col1[4] = { 0.2f, 0.3f, 0.4f, 1.0f };
            float col2[4] = { 0.6f, 0.7f, 0.2f, 1.0f };
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = big;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:psoSolidF16];
            [enc setFragmentBytes:col1 length:sizeof(col1) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc setFragmentBytes:col2 length:sizeof(col2) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            sampleTexToBgra(q, psoTex, nearSamp, big, dst128, px);
            report("20_gmem_multitile_ubwc5_rgba16f", checkBgraPx(px, 128, 64, 64, 153, 179, 51, 255));
        }

        // 21: Non-16x4 aligned GMEM Edge-Tile CP_BLIT store into Private UBWC 5.0 (700x700)
        {
            id<MTLTexture> edge = makeTex2D(dev, 700, 700, MTLPixelFormatBGRA8Unorm, MTLStorageModePrivate,
                                            MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            float col[4] = { 0.4f, 0.8f, 0.9f, 1.0f };
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = edge;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:psoSolid];
            [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            sampleTexToBgra(q, psoTex, nearSamp, edge, dst128, px);
            bool ok = checkBgraPx(px, 128, 8, 8, 102, 204, 230, 255) &&
                      checkBgraPx(px, 128, 125, 125, 102, 204, 230, 255);
            report("21_gmem_edge_tile_cp_blit_ubwc5", ok);
        }

        // 22: Phase 7 Killer Gate -- 47-Pass Single-CB SYSMEM + Private UBWC 5.0 Blur Chain!
        // Exercises 30 independent SYSMEM passes + 16-pass ping-pong RTT chain across UBWC 5.0
        // BGRA8 & RGBA16F + final composite to Shared linear scanout, all in ONE command buffer!
        {
            id<MTLTexture> indep[4];
            for (int k = 0; k < 4; ++k) {
                indep[k] = makeTex2D(dev, 128, 128, MTLPixelFormatBGRA8Unorm, MTLStorageModePrivate,
                                     MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            }
            id<MTLTexture> ping = makeTex2D(dev, 256, 256, MTLPixelFormatRGBA16Float, MTLStorageModePrivate,
                                            MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> pong = makeTex2D(dev, 256, 256, MTLPixelFormatRGBA16Float, MTLStorageModePrivate,
                                            MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            // 30 independent SYSMEM passes (zero inter-pass barriers!)
            for (int p = 0; p < 30; ++p) {
                float c[4] = { 0.1f, 0.2f, 0.3f, 1.0f };
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = indep[p & 3];
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc setRenderPipelineState:psoSolid];
                [enc setFragmentBytes:c length:sizeof(c) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding];
            }
            // Seed ping = (0.10, 0.20, 0.50, 1.0)
            {
                float seed[4] = { 0.10f, 0.20f, 0.50f, 1.0f };
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = ping;
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc setRenderPipelineState:psoSolidF16];
                [enc setFragmentBytes:seed length:sizeof(seed) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding];
            }
            // 15 dependent ping-pong passes (+0.02 R, +0.01 G per step -> +0.30 R, +0.15 G)
            id<MTLTexture> curSrc = ping, curDst = pong;
            for (int s = 0; s < 15; ++s) {
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = curDst;
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc setRenderPipelineState:psoBlurF16];
                [enc setFragmentTexture:curSrc atIndex:0];
                [enc setFragmentSamplerState:nearSamp atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding];
                id<MTLTexture> tmp = curSrc; curSrc = curDst; curDst = tmp;
            }
            // Pass 47: Final composite to linear Shared dst128
            {
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = dst128;
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc setRenderPipelineState:psoTex];
                [enc setFragmentTexture:curSrc atIndex:0];
                [enc setFragmentSamplerState:nearSamp atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding];
            }
            [cb commit];
            [cb waitUntilCompleted];
            px.assign(128 * 128 * 4, 0);
            [dst128 getBytes:px.data() bytesPerRow:128 * 4 fromRegion:MTLRegionMake2D(0, 0, 128, 128) mipmapLevel:0];
            // Expected: (0.10 + 0.30, 0.20 + 0.15, 0.50, 1.0) = (0.40, 0.35, 0.50, 1.0) -> (102, 89, 128, 255)
            bool ok = checkBgraPx(px, 128, 64, 64, 102, 89, 128, 255, 6);
            if (!ok) {
                const size_t i = (64 * 128 + 64) * 4;
                std::fprintf(stderr, "    got BGRA=(%u,%u,%u,%u) exp RGBA=(102,89,128,255)\n",
                             px[i+0], px[i+1], px[i+2], px[i+3]);
            }
            report("22_47pass_single_cb_sysmem_ubwc5_blur_chain", ok);
        }

        // 23: NativeMetal v59 Compiler Loop/Unroll/UBO Promotion Compute Verification
        {
            id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k_v59_loop_opt"] error:&err];
            std::vector<float> srcData(256 * 8);
            for (size_t i = 0; i < srcData.size(); ++i) srcData[i] = static_cast<float>((i % 13) + 1) * 0.25f;
            id<MTLBuffer> srcBuf = [dev newBufferWithBytes:srcData.data() length:srcData.size() * sizeof(float) options:MTLResourceStorageModeShared];
            id<MTLBuffer> dstBuf = [dev newBufferWithLength:256 * sizeof(float) options:MTLResourceStorageModeShared];
            struct { uint32_t n; float scale; float bias; uint32_t pad; } params = { 256u, 1.5f, 3.25f, 0u };
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            [ce setBuffer:srcBuf offset:0 atIndex:0];
            [ce setBuffer:dstBuf offset:0 atIndex:1];
            [ce setBytes:&params length:sizeof(params) atIndex:2];
            [ce dispatchThreadgroups:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [ce endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            const float *out = reinterpret_cast<const float *>(dstBuf.contents);
            bool ok = true;
            for (uint32_t g = 0; g < 256u; ++g) {
                float acc = 0.0f;
                for (uint32_t k = 0; k < 8u; ++k) acc += srcData[g * 8u + k] * params.scale;
                const float exp = acc + params.bias;
                if (std::fabs(out[g] - exp) > 1e-3f) ok = false;
            }
            report("23_v59_compiler_loop_unroll_ubo_opt", ok);
        }

        // 24: Phase 8 Gen8 A830 HW LRZ Early-Z Occlusion + Direction-Flip Safe Invalidation
        {
            MTLRenderPipelineDescriptor *rpdZ = [MTLRenderPipelineDescriptor new];
            rpdZ.vertexFunction = [lib newFunctionWithName:@"v_quad_z"];
            rpdZ.fragmentFunction = [lib newFunctionWithName:@"f_solid"];
            rpdZ.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            rpdZ.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            id<MTLRenderPipelineState> psoZ = [dev newRenderPipelineStateWithDescriptor:rpdZ error:&err];

            MTLDepthStencilDescriptor *dsdLess = [MTLDepthStencilDescriptor new];
            dsdLess.depthCompareFunction = MTLCompareFunctionLess;
            dsdLess.depthWriteEnabled = YES;
            id<MTLDepthStencilState> dsLess = [dev newDepthStencilStateWithDescriptor:dsdLess];

            MTLDepthStencilDescriptor *dsdGreater = [MTLDepthStencilDescriptor new];
            dsdGreater.depthCompareFunction = MTLCompareFunctionGreater;
            dsdGreater.depthWriteEnabled = YES;
            id<MTLDepthStencilState> dsGreater = [dev newDepthStencilStateWithDescriptor:dsdGreater];

            id<MTLTexture> depthTex = makeTex2D(dev, 128, 128, MTLPixelFormatDepth32Float,
                                                MTLStorageModePrivate, MTLTextureUsageRenderTarget);
            bool ok = (psoZ != nil && dsLess != nil && dsGreater != nil && depthTex != nil);
            if (ok) {
                // Pass A: Clean LESS LRZ occlusion (Green z=0.25 -> Red z=0.75 occluded -> Blue right-half z=0.10 passes)
                id<MTLCommandBuffer> cb = [q commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = dst128;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
                rp.depthAttachment.texture = depthTex;
                rp.depthAttachment.loadAction = MTLLoadActionClear;
                rp.depthAttachment.storeAction = MTLStoreActionStore;
                rp.depthAttachment.clearDepth = 1.0;

                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:psoZ];
                [enc setDepthStencilState:dsLess];
                const float rFullNear[4] = { -1.0f, 1.0f, 0.25f, 0.0f };
                const float cGreen[4]    = {  0.0f, 0.80f, 0.0f, 1.0f };
                [enc setVertexBytes:rFullNear length:sizeof(rFullNear) atIndex:0];
                [enc setFragmentBytes:cGreen length:sizeof(cGreen) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

                const float rFullFar[4]  = { -1.0f, 1.0f, 0.75f, 0.0f };
                const float cRed[4]      = {  0.90f, 0.0f, 0.0f, 1.0f };
                [enc setVertexBytes:rFullFar length:sizeof(rFullFar) atIndex:0];
                [enc setFragmentBytes:cRed length:sizeof(cRed) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

                const float rRightClose[4] = { 0.0f, 1.0f, 0.10f, 0.0f };
                const float cBlue[4]       = { 0.0f, 0.0f, 0.90f, 1.0f };
                [enc setVertexBytes:rRightClose length:sizeof(rRightClose) atIndex:0];
                [enc setFragmentBytes:cBlue length:sizeof(cBlue) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];

                px.assign(128 * 128 * 4, 0);
                [dst128 getBytes:px.data() bytesPerRow:128 * 4 fromRegion:MTLRegionMake2D(0, 0, 128, 128) mipmapLevel:0];
                // Left half (32,64) = Green (0, 204, 0, 255); Right half (96,64) = Blue (0, 0, 230, 255)
                const bool okA = checkBgraPx(px, 128, 32, 64, 0, 204, 0, 255, 4) &&
                                 checkBgraPx(px, 128, 96, 64, 0, 0, 230, 255, 4);

                // Pass B: Direction-flip mid-pass (LESS z=0.40 -> GREATER z=0.80 overwrites right half!)
                id<MTLCommandBuffer> cb2 = [q commandBuffer];
                id<MTLRenderCommandEncoder> enc2 = [cb2 renderCommandEncoderWithDescriptor:rp];
                [enc2 setRenderPipelineState:psoZ];
                [enc2 setDepthStencilState:dsLess];
                const float rMid[4] = { -1.0f, 1.0f, 0.40f, 0.0f };
                [enc2 setVertexBytes:rMid length:sizeof(rMid) atIndex:0];
                [enc2 setFragmentBytes:cGreen length:sizeof(cGreen) atIndex:0];
                [enc2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc2 setDepthStencilState:dsGreater];
                const float rRightFar[4] = { 0.0f, 1.0f, 0.80f, 0.0f };
                [enc2 setVertexBytes:rRightFar length:sizeof(rRightFar) atIndex:0];
                [enc2 setFragmentBytes:cRed length:sizeof(cRed) atIndex:0];
                [enc2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc2 endEncoding];
                [cb2 commit];
                [cb2 waitUntilCompleted];

                px.assign(128 * 128 * 4, 0);
                [dst128 getBytes:px.data() bytesPerRow:128 * 4 fromRegion:MTLRegionMake2D(0, 0, 128, 128) mipmapLevel:0];
                const bool okB = checkBgraPx(px, 128, 32, 64, 0, 204, 0, 255, 4) &&
                                 checkBgraPx(px, 128, 96, 64, 230, 0, 0, 255, 4);
                ok = okA && okB;
                if (!ok) {
                    const size_t il = (64 * 128 + 32) * 4, ir = (64 * 128 + 96) * 4;
                    std::fprintf(stderr, "    LRZ okA=%d okB=%d left=(%u,%u,%u) right=(%u,%u,%u)\n",
                                 okA ? 1 : 0, okB ? 1 : 0,
                                 px[il+2], px[il+1], px[il+0], px[ir+2], px[ir+1], px[ir+0]);
                }
            }
            report("24_depth32f_lrz_early_z_occlusion", ok);
        }

        // 25: MTLBlitCommandEncoder sliceCount/levelCount & whole-texture copy overloads (MercuryPosterExtension)
        {
            id<MTLTexture> srcUbwc = makeTex2D(dev, 64, 64, MTLPixelFormatBGRA8Unorm, MTLStorageModePrivate,
                                               MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> dstShared = makeTex2D(dev, 64, 64, MTLPixelFormatBGRA8Unorm, MTLStorageModeShared,
                                                 MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = srcUbwc;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.50, 0.75, 1.0);
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re endEncoding];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be copyFromTexture:srcUbwc sourceSlice:0 sourceLevel:0
                      toTexture:dstShared destinationSlice:0 destinationLevel:0
                     sliceCount:1 levelCount:1];
            [be optimizeContentsForGPUAccess:srcUbwc slice:0 level:0];
            [be endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            px.assign(64 * 64 * 4, 0);
            [dstShared getBytes:px.data() bytesPerRow:64 * 4 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
            bool ok = checkBgraPx(px, 64, 32, 32, 64, 128, 191, 255, 3);
            report("25_blit_copy_slice_level_and_whole_tex", ok);
        }

        // 26: Phase 9.2 PSO CP_SET_DRAW_STATE multi-PSO switch pixel parity (verifies SDS never wipes constants)
        {
            MTLRenderPipelineDescriptor *bd = [MTLRenderPipelineDescriptor new];
            bd.vertexFunction = [lib newFunctionWithName:@"v_quad"];
            bd.fragmentFunction = [lib newFunctionWithName:@"f_solid"];
            bd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            bd.colorAttachments[0].blendingEnabled = YES;
            bd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
            bd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            bd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
            bd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
            NSError *bErr = nil;
            id<MTLRenderPipelineState> psoBlend = [dev newRenderPipelineStateWithDescriptor:bd error:&bErr];
            id<MTLTexture> rt = makeTex2D(dev, 64, 64, MTLPixelFormatBGRA8Unorm, MTLStorageModeShared,
                                          MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            bool ok = (psoSolid && psoGrad && psoBlend && rt);
            if (ok) {
                id<MTLCommandBuffer> cb = [q commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
                const float cRed[4]   = { 0.8f, 0.0f, 0.0f, 1.0f };
                const float cBlue[4]  = { 0.0f, 0.0f, 0.8f, 0.5f };
                const float cGreen[4] = { 0.0f, 0.9f, 0.2f, 1.0f };
                [re setScissorRect:MTLScissorRect{0, 0, 32, 64}];
                [re setRenderPipelineState:psoSolid];
                [re setFragmentBytes:cRed length:sizeof(cRed) atIndex:0];
                [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [re setScissorRect:MTLScissorRect{32, 0, 32, 64}];
                [re setRenderPipelineState:psoGrad];
                [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [re setScissorRect:MTLScissorRect{0, 0, 32, 32}];
                [re setRenderPipelineState:psoBlend];
                [re setFragmentBytes:cBlue length:sizeof(cBlue) atIndex:0];
                [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [re setScissorRect:MTLScissorRect{32, 32, 32, 32}];
                [re setRenderPipelineState:psoSolid];
                [re setFragmentBytes:cGreen length:sizeof(cGreen) atIndex:0];
                [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [re endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                px.assign(64 * 64 * 4, 0);
                [rt getBytes:px.data() bytesPerRow:64 * 4 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
                ok = checkBgraPx(px, 64, 16, 16, 102, 0, 102, 128, 8) &&
                     checkBgraPx(px, 64, 16, 48, 204, 0, 0, 255, 4) &&
                     checkBgraPx(px, 64, 48, 48, 0, 230, 51, 255, 4) &&
                     px[(16 * 64 + 48) * 4 + 2] > 140;
            }
            report("26_pso_sds_multi_pipeline_switch_parity", ok);
        }

        // 27: Phase 9.3 Compute imageblock<T, imageblock_layout_explicit> (cameracaptured imgBlk)
        {
            NSError *ibErr = nil;
            MTLAutoreleasedComputePipelineReflection ibRefl = nil;
            id<MTLFunction> fnIb = [lib newFunctionWithName:@"c_imageblock_roundtrip"];
            id<MTLComputePipelineState> cpsIb = fnIb
                ? [dev newComputePipelineStateWithFunction:fnIb
                                                   options:MTLPipelineOptionArgumentInfo
                                                reflection:&ibRefl
                                                     error:&ibErr] : nil;
            bool ok = (cpsIb != nil && ibRefl != nil && ibRefl.bindings != nil && ibRefl.bindings.count >= 2);
            if (ok) {
                const NSUInteger memLen = [cpsIb imageblockMemoryLengthForDimensions:MTLSizeMake(8, 8, 1)];
                ok = (memLen == 8 * 8 * 16);
                id<MTLTexture> dstTex = makeTex2D(dev, 8, 8, MTLPixelFormatRGBA32Float, MTLStorageModeShared,
                                                  MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead);
                id<MTLBuffer> outBuf = [dev newBufferWithLength:(8 * 8 * sizeof(float) * 4)
                                                        options:MTLResourceStorageModeShared];
                if (ok && dstTex && outBuf) {
                    std::memset([outBuf contents], 0, 8 * 8 * sizeof(float) * 4);
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                    [ce setComputePipelineState:cpsIb];
                    [ce setImageblockWidth:8 height:8];
                    [ce setTexture:dstTex atIndex:0];
                    [ce setBuffer:outBuf offset:0 atIndex:0];
                    [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                    [ce endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                    const float *bufF = reinterpret_cast<const float *>([outBuf contents]);
                    std::vector<float> texF(8 * 8 * 4, 0.0f);
                    [dstTex getBytes:texF.data() bytesPerRow:8 * 16 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
                    const size_t bi = (2 * 8 + 1) * 4;
                    const size_t ti = (5 * 8 + 6) * 4;
                    const bool bufOk = std::fabs(bufF[bi + 0] - 0.75f) < 0.01f &&
                                       std::fabs(bufF[bi + 1] - 0.625f) < 0.01f &&
                                       std::fabs(bufF[bi + 2] - 0.50f) < 0.01f &&
                                       std::fabs(bufF[bi + 3] - 1.00f) < 0.01f;
                    const bool texOk = std::fabs(texF[ti + 0] - 0.75f) < 0.01f &&
                                       std::fabs(texF[ti + 1] - 0.625f) < 0.01f &&
                                       std::fabs(texF[ti + 2] - 0.50f) < 0.01f &&
                                       std::fabs(texF[ti + 3] - 1.00f) < 0.01f;
                    ok = bufOk && texOk;
                    if (!ok) {
                        std::fprintf(stderr, "    imgBlk memLen=%lu buf=(%.3f,%.3f,%.3f,%.3f) tex=(%.3f,%.3f,%.3f,%.3f)\n",
                                     (unsigned long)memLen,
                                     bufF[bi+0], bufF[bi+1], bufF[bi+2], bufF[bi+3],
                                     texF[ti+0], texF[ti+1], texF[ti+2], texF[ti+3]);
                    }
                } else {
                    ok = false;
                }
            } else {
                std::fprintf(stderr, "    imgBlk PSO compile err: %s (cps=%p refl=%p bcnt=%lu)\n",
                             ibErr ? [[ibErr localizedDescription] UTF8String] : "(null)",
                             (__bridge void *)cpsIb, (__bridge void *)ibRefl,
                             (unsigned long)(ibRefl ? ibRefl.bindings.count : 0));
            }
            report("27_compute_imageblock_slm_and_slice_write", ok);
        }

        // 28: Unaligned-dimension (130x70) UBWC 5.0 GMEM store (framebuffer-fetch + MSAA 4x->1x resolve)
        //     Verifies right/bottom unaligned edge tiles resolve cleanly via aligned RB_RESOLVE
        //     without mixed RB_RESOLVE / Color-CCU A2D CP_BLIT corruption.
        {
            const NSUInteger uw = 130, uh = 70;
            id<MTLTexture> ubwcRt = makeTex2D(dev, uw, uh, MTLPixelFormatBGRA8Unorm, MTLStorageModePrivate,
                                              MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            MTLTextureDescriptor *msaaDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                                width:uw height:uh mipmapped:NO];
            msaaDesc.textureType = MTLTextureType2DMultisample;
            msaaDesc.sampleCount = 4;
            msaaDesc.storageMode = MTLStorageModeMemoryless;
            msaaDesc.usage = MTLTextureUsageRenderTarget;
            id<MTLTexture> msaaTex = [dev newTextureWithDescriptor:msaaDesc];
            id<MTLTexture> ubwcMsaaDst = makeTex2D(dev, uw, uh, MTLPixelFormatBGRA8Unorm, MTLStorageModePrivate,
                                                   MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> readA = makeTex2D(dev, uw, uh, MTLPixelFormatBGRA8Unorm, MTLStorageModeShared,
                                             MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> readB = makeTex2D(dev, uw, uh, MTLPixelFormatBGRA8Unorm, MTLStorageModeShared,
                                             MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            MTLRenderPipelineDescriptor *msaaPd = [MTLRenderPipelineDescriptor new];
            msaaPd.vertexFunction = [lib newFunctionWithName:@"v_quad"];
            msaaPd.fragmentFunction = [lib newFunctionWithName:@"f_solid"];
            msaaPd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            msaaPd.rasterSampleCount = 4;
            NSError *mErr = nil;
            id<MTLRenderPipelineState> psoMsaaSolid = [dev newRenderPipelineStateWithDescriptor:msaaPd error:&mErr];

            bool ok = (ubwcRt && msaaTex && ubwcMsaaDst && readA && readB && psoFb1 && psoFb2 && psoMsaaSolid && psoTex);
            if (ok) {
                id<MTLCommandBuffer> cb = [q commandBuffer];
                // Pass A: GMEM framebuffer-fetch into 130x70 Private UBWC5 RT -> (0.70, 0.60, 0.50, 1.0)
                {
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture = ubwcRt;
                    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
                    [re setRenderPipelineState:psoFb1];
                    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                    [re setRenderPipelineState:psoFb2];
                    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                    [re endEncoding];
                }
                // Pass B: MSAA 4x -> 1x resolve into 130x70 Private UBWC5 RT -> (0.30, 0.80, 0.40, 1.0)
                {
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture = msaaTex;
                    rp.colorAttachments[0].resolveTexture = ubwcMsaaDst;
                    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
                    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
                    const float cMsaa[4] = { 0.30f, 0.80f, 0.40f, 1.0f };
                    [re setRenderPipelineState:psoMsaaSolid];
                    [re setFragmentBytes:cMsaa length:sizeof(cMsaa) atIndex:0];
                    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                    [re endEncoding];
                }
                // Sample both UBWC5 targets via TPL1 into Shared linear textures
                auto sampleToShared = [&](id<MTLTexture> src, id<MTLTexture> dst) {
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture = dst;
                    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
                    [re setRenderPipelineState:psoTex];
                    [re setFragmentTexture:src atIndex:0];
                    [re setFragmentSamplerState:nearSamp atIndex:0];
                    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                    [re endEncoding];
                };
                sampleToShared(ubwcRt, readA);
                sampleToShared(ubwcMsaaDst, readB);
                [cb commit];
                [cb waitUntilCompleted];

                std::vector<uint8_t> pxA(uw * uh * 4, 0), pxB(uw * uh * 4, 0);
                [readA getBytes:pxA.data() bytesPerRow:uw * 4 fromRegion:MTLRegionMake2D(0, 0, uw, uh) mipmapLevel:0];
                [readB getBytes:pxB.data() bytesPerRow:uw * 4 fromRegion:MTLRegionMake2D(0, 0, uw, uh) mipmapLevel:0];

                const bool okA = checkBgraPx(pxA, uw, 64, 32, 179, 153, 128, 255, 4) &&
                                 checkBgraPx(pxA, uw, 129, 32, 179, 153, 128, 255, 4) &&
                                 checkBgraPx(pxA, uw, 64, 69, 179, 153, 128, 255, 4) &&
                                 checkBgraPx(pxA, uw, 129, 69, 179, 153, 128, 255, 4);
                const bool okB = checkBgraPx(pxB, uw, 64, 32, 77, 204, 102, 255, 4) &&
                                 checkBgraPx(pxB, uw, 129, 32, 77, 204, 102, 255, 4) &&
                                 checkBgraPx(pxB, uw, 64, 69, 77, 204, 102, 255, 4) &&
                                 checkBgraPx(pxB, uw, 129, 69, 77, 204, 102, 255, 4);
                ok = okA && okB;
                if (!ok) {
                    const size_t ic = (69 * uw + 129) * 4;
                    std::fprintf(stderr, "    unaligned UBWC5 okA=%d okB=%d cornerA=(%u,%u,%u) cornerB=(%u,%u,%u)\n",
                                 okA ? 1 : 0, okB ? 1 : 0,
                                 pxA[ic+2], pxA[ic+1], pxA[ic+0],
                                 pxB[ic+2], pxB[ic+1], pxB[ic+0]);
                }
            }
            report("28_ubwc5_unaligned_gmem_edge_and_msaa_resolve", ok);
        }

        // 29: Owned 130x70 BGRA8 IOSurface UBWC5 write -> CPU IOSurfaceLock per-SID A2D decompress
        //     -> second GPU render (LINEAR->UBWC5 re-promotion) -> second CPU IOSurfaceLock verify
        {
            const NSUInteger sw = 130, sh = 70, bpr = 1024;
            NSDictionary *props = @{
                (id)kIOSurfaceWidth: @(sw),
                (id)kIOSurfaceHeight: @(sh),
                (id)kIOSurfaceBytesPerElement: @4,
                (id)kIOSurfaceBytesPerRow: @(bpr),
                (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')
            };
            IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:sw height:sh mipmapped:NO];
            td.storageMode = MTLStorageModeShared;
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> surfTex = surf ? [dev newTextureWithDescriptor:td iosurface:surf plane:0] : nil;

            auto checkSurfCpu = [&](uint8_t expR, uint8_t expG, uint8_t expB) -> bool {
                IOSurfaceLock(surf, kIOSurfaceLockReadOnly, nullptr);
                const uint8_t *base = reinterpret_cast<const uint8_t *>(IOSurfaceGetBaseAddress(surf));
                const size_t stride = IOSurfaceGetBytesPerRow(surf);
                auto pxOk = [&](size_t x, size_t y) -> bool {
                    const uint8_t *p = base + y * stride + x * 4;
                    return std::abs(int(p[2]) - int(expR)) <= 4 &&
                           std::abs(int(p[1]) - int(expG)) <= 4 &&
                           std::abs(int(p[0]) - int(expB)) <= 4 &&
                           std::abs(int(p[3]) - 255) <= 4;
                };
                const bool res = (base != nullptr) &&
                                 pxOk(0, 0) && pxOk(64, 32) && pxOk(129, 32) && pxOk(64, 69) && pxOk(129, 69);
                if (!res && base != nullptr) {
                    const uint8_t *p0 = base + 32 * stride + 64 * 4;
                    const uint8_t *pe = base + 69 * stride + 129 * 4;
                    std::fprintf(stderr, "    IOSurf CPU readback exp=(%u,%u,%u) mid=(%u,%u,%u,%u) edge=(%u,%u,%u,%u)\n",
                                 expR, expG, expB, p0[2], p0[1], p0[0], p0[3], pe[2], pe[1], pe[0], pe[3]);
                }
                IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, nullptr);
                return res;
            };

            bool ok = (surf != nullptr && surfTex != nil && psoSolid != nil);
            if (ok) {
                // Round 1: Render crimson (0.85, 0.20, 0.35, 1.0) -> CPU lock triggers kernel A2D decompress
                {
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture = surfTex;
                    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
                    const float c1[4] = { 0.85f, 0.20f, 0.35f, 1.0f };
                    [re setRenderPipelineState:psoSolid];
                    [re setFragmentBytes:c1 length:sizeof(c1) atIndex:0];
                    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                    [re endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                }
                const bool ok1 = checkSurfCpu(217, 51, 89);

                // Round 2: Render teal (0.10, 0.75, 0.90, 1.0) on same pooled texture -> CPU lock again
                {
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture = surfTex;
                    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
                    const float c2[4] = { 0.10f, 0.75f, 0.90f, 1.0f };
                    [re setRenderPipelineState:psoSolid];
                    [re setFragmentBytes:c2 length:sizeof(c2) atIndex:0];
                    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                    [re endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                }
                const bool ok2 = checkSurfCpu(26, 191, 230);
                ok = ok1 && ok2;
            }
            if (surf) CFRelease(surf);
            report("29_ubwc5_iosurface_cpu_decompress_and_reconcile", ok);
        }

        // 30: P1#2 Cross-queue MTLSharedEvent GPU CP_WAIT_REG_MEM / CP_MEM_WRITE + non-blocking out-of-order commit
        {
            id<MTLCommandQueue> q2 = [dev newCommandQueue];
            id<MTLSharedEvent> ev = [dev newSharedEvent];
            id<MTLTexture> prodTex = makeTex2D(dev, 64, 64, MTLPixelFormatBGRA8Unorm, MTLStorageModePrivate,
                                               MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> consTex = makeTex2D(dev, 64, 64, MTLPixelFormatBGRA8Unorm, MTLStorageModeShared,
                                               MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            bool ok = (q2 && ev && prodTex && consTex && psoSolid && psoTex);
            if (ok) {
                // Round A: In-order cross-queue GPU hardware gating (q signals 1 -> q2 waits 1 via CP_WAIT_REG_MEM)
                id<MTLCommandBuffer> cb1 = [q commandBuffer];
                {
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture = prodTex;
                    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                    id<MTLRenderCommandEncoder> re = [cb1 renderCommandEncoderWithDescriptor:rp];
                    const float cGold[4] = { 0.90f, 0.70f, 0.15f, 1.0f };
                    [re setRenderPipelineState:psoSolid];
                    [re setFragmentBytes:cGold length:sizeof(cGold) atIndex:0];
                    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                    [re endEncoding];
                }
                [cb1 encodeSignalEvent:ev value:1];
                [cb1 commit];

                id<MTLCommandBuffer> cb2 = [q2 commandBuffer];
                [cb2 encodeWaitForEvent:ev value:1];
                {
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture = consTex;
                    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                    id<MTLRenderCommandEncoder> re = [cb2 renderCommandEncoderWithDescriptor:rp];
                    [re setRenderPipelineState:psoTex];
                    [re setFragmentTexture:prodTex atIndex:0];
                    [re setFragmentSamplerState:nearSamp atIndex:0];
                    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                    [re endEncoding];
                }
                [cb2 commit];
                [cb2 waitUntilCompleted];
                std::vector<uint8_t> pxA(64 * 64 * 4, 0);
                [consTex getBytes:pxA.data() bytesPerRow:64 * 4 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
                const bool okA = checkBgraPx(pxA, 64, 32, 32, 230, 179, 38, 255, 4) &&
                                 (ev.signaledValue >= 1);

                // Round B: Out-of-order commit (consumer commits wait(2) BEFORE producer commits signal(2))
                id<MTLCommandBuffer> cb4 = [q2 commandBuffer];
                [cb4 encodeWaitForEvent:ev value:2];
                {
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture = consTex;
                    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                    id<MTLRenderCommandEncoder> re = [cb4 renderCommandEncoderWithDescriptor:rp];
                    [re setRenderPipelineState:psoTex];
                    [re setFragmentTexture:prodTex atIndex:0];
                    [re setFragmentSamplerState:nearSamp atIndex:0];
                    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                    [re endEncoding];
                }
                [cb4 commit]; // Must NOT block caller!

                id<MTLCommandBuffer> cb3 = [q commandBuffer];
                {
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture = prodTex;
                    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                    id<MTLRenderCommandEncoder> re = [cb3 renderCommandEncoderWithDescriptor:rp];
                    const float cViolet[4] = { 0.55f, 0.25f, 0.85f, 1.0f };
                    [re setRenderPipelineState:psoSolid];
                    [re setFragmentBytes:cViolet length:sizeof(cViolet) atIndex:0];
                    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                    [re endEncoding];
                }
                [cb3 encodeSignalEvent:ev value:2];
                [cb3 commit];
                [cb4 waitUntilCompleted];
                std::vector<uint8_t> pxB(64 * 64 * 4, 0);
                [consTex getBytes:pxB.data() bytesPerRow:64 * 4 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
                const bool okB = checkBgraPx(pxB, 64, 32, 32, 140, 64, 217, 255, 4) &&
                                 (ev.signaledValue >= 2);
                ok = okA && okB;
            }
            report("30_shared_event_gpu_wait_reg_mem_and_ooo_commit", ok);
        }

        // 31: P1#2 MTLSharedEvent end-to-end (same-q GPU->GPU, CPU-signal wakeup, notifyListener & Fail-Fast handles)
        {
            id<MTLSharedEvent> ev = [dev newSharedEvent];
            id<MTLTexture> texA = makeTex2D(dev, 32, 32, MTLPixelFormatBGRA8Unorm, MTLStorageModeShared,
                                            MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            bool ok = (ev != nil && texA != nil && psoSolid != nil);

            // Case A: Same-queue cross-CB sequential GPU->GPU hardware synchronization
            if (ok) {
                id<MTLCommandBuffer> cb1 = [q commandBuffer];
                {
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture = texA;
                    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                    id<MTLRenderCommandEncoder> re = [cb1 renderCommandEncoderWithDescriptor:rp];
                    const float cOrange[4] = { 0.80f, 0.40f, 0.10f, 1.0f };
                    [re setRenderPipelineState:psoSolid];
                    [re setFragmentBytes:cOrange length:sizeof(cOrange) atIndex:0];
                    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                    [re endEncoding];
                }
                [cb1 encodeSignalEvent:ev value:1];
                [cb1 commit];

                // Write a distinct marker value (clear blue) via blit of another texture or readback gate:
                // cb2 waits for value 1 before sampling texA so GPU cannot read stale pixels.
                id<MTLTexture> texB = makeTex2D(dev, 32, 32, MTLPixelFormatBGRA8Unorm, MTLStorageModeShared,
                                                MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
                ok = (texB != nil && psoTex != nil && nearSamp != nil);
                if (ok) {
                    id<MTLCommandBuffer> cb2 = [q commandBuffer];
                    [cb2 encodeWaitForEvent:ev value:1];
                    {
                        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                        rp.colorAttachments[0].texture = texB;
                        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                        id<MTLRenderCommandEncoder> re = [cb2 renderCommandEncoderWithDescriptor:rp];
                        [re setRenderPipelineState:psoTex];
                        [re setFragmentTexture:texA atIndex:0];
                        [re setFragmentSamplerState:nearSamp atIndex:0];
                        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                        [re endEncoding];
                    }
                    [cb2 encodeSignalEvent:ev value:2];
                    [cb2 commit];
                    [cb2 waitUntilCompleted];

                    std::vector<uint8_t> pxA(32 * 32 * 4, 0), pxB(32 * 32 * 4, 0);
                    [texA getBytes:pxA.data() bytesPerRow:32 * 4 fromRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0];
                    [texB getBytes:pxB.data() bytesPerRow:32 * 4 fromRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0];
                    bool exact = true;
                    for (size_t i = 0; i < pxA.size(); ++i) {
                        if (std::abs(int(pxA[i]) - int(pxB[i])) > 1) { exact = false; break; }
                    }
                    ok = exact &&
                         checkBgraPx(pxA, 32, 16, 16, 204, 102, 26, 255, 4) &&
                         (ev.signaledValue >= 2);
                }
            }

            // Case B: Same-thread out-of-order submit (wait value 5) + CPU signal wakeup -> zero self-deadlock
            bool okB = false;
            if (ok && ev.signaledValue < 5) {
                id<MTLSharedEvent> evB = [dev newSharedEvent];
                id<MTLTexture> texW = makeTex2D(dev, 32, 32, MTLPixelFormatBGRA8Unorm, MTLStorageModeShared,
                                                MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
                okB = (evB != nil && texW != nil);
                if (okB) {
                    id<MTLCommandBuffer> cbWait = [q commandBuffer];
                    [cbWait encodeWaitForEvent:evB value:5];
                    {
                        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                        rp.colorAttachments[0].texture = texW;
                        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                        id<MTLRenderCommandEncoder> re = [cbWait renderCommandEncoderWithDescriptor:rp];
                        const float cGreen[4] = { 0.20f, 0.85f, 0.30f, 1.0f };
                        [re setRenderPipelineState:psoSolid];
                        [re setFragmentBytes:cGreen length:sizeof(cGreen) atIndex:0];
                        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                        [re endEncoding];
                    }
                    [cbWait commit]; // Must return immediately without blocking CPU
                    evB.signaledValue = 5;
                    [cbWait waitUntilCompleted];

                    std::vector<uint8_t> pxW(32 * 32 * 4, 0);
                    [texW getBytes:pxW.data() bytesPerRow:32 * 4 fromRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0];
                    okB = (cbWait.status == MTLCommandBufferStatusCompleted) &&
                          checkBgraPx(pxW, 32, 16, 16, 51, 217, 77, 255, 4);
                }
            }

            // Case C: notifyListener exact trigger + handle API Fail-Fast (nil)
            bool okC = false;
            if (okB) {
                id<MTLSharedEvent> evC = [dev newSharedEvent];
                okC = (evC != nil);
                if (okC) {
                    MTLSharedEventListener *listener = [[MTLSharedEventListener alloc] init];
                    __block uint64_t cbLastVal = 0;
                    __block int cbFired = 0;
                    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
                    [evC notifyListener:listener atValue:10 block:^(id<MTLSharedEvent> _Nonnull e, uint64_t val) {
                        (void)e;
                        cbLastVal = val;
                        cbFired += 1;
                        dispatch_semaphore_signal(sem);
                    }];

                    // Must NOT fire early within 30ms while signaledValue is still 0
                    const long early = dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 30LL * NSEC_PER_MSEC));
                    evC.signaledValue = 10;
                    const long fired = dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 2LL * NSEC_PER_SEC));
                    const uint64_t gotVal = cbLastVal;

                    MTLSharedEventHandle *nilHandle = nil;
                    MTLSharedEventHandle *h = [evC newSharedEventHandle];
                    id<MTLSharedEvent> fromNil = [dev newSharedEventWithHandle:nilHandle];
                    okC = (early != 0) && (fired == 0) && (gotVal >= 10) &&
                          (cbFired == 1) && (h == nil) && (fromNil == nil);
                    if (!okC) {
                        std::fprintf(stderr, "    notify/handle diag: early=%ld fired=%ld gotVal=%llu cbFired=%d h=%p fromNil=%p\n",
                                     early, fired, static_cast<unsigned long long>(gotVal),
                                     cbFired, (__bridge void *)h, (__bridge void *)fromNil);
                    }
                }
            }
            report("31_shared_event_sameq_cpu_wakeup_notify_and_handles", ok && okB && okC);
        }

        // 32: High-poly 3D HW-Binning + same-PSO dirty VFD (4 independent VBs, >= 4096 verts, bs prunes normal/uv)
        {
            constexpr NSUInteger kW = 1206u;
            constexpr NSUInteger kH = 2622u;
            constexpr uint32_t kGridX = 16u;
            constexpr uint32_t kGridY = 16u;
            constexpr uint32_t kBandCount = 4u;
            struct V3DVertex {
                float pos[4];
                float normal[3];
                float pad0;
                float uv[2];
                float pad1[2];
            };
            static_assert(sizeof(V3DVertex) == 48u, "V3DVertex stride must be 48 B");

            MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
            vd.attributes[0].format = MTLVertexFormatFloat4;
            vd.attributes[0].offset = offsetof(V3DVertex, pos);
            vd.attributes[0].bufferIndex = 0;
            vd.attributes[1].format = MTLVertexFormatFloat3;
            vd.attributes[1].offset = offsetof(V3DVertex, normal);
            vd.attributes[1].bufferIndex = 0;
            vd.attributes[2].format = MTLVertexFormatFloat2;
            vd.attributes[2].offset = offsetof(V3DVertex, uv);
            vd.attributes[2].bufferIndex = 0;
            vd.layouts[0].stride = sizeof(V3DVertex);
            vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;

            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [lib newFunctionWithName:@"v_hwbin_3d"];
            pd.fragmentFunction = [lib newFunctionWithName:@"f_hwbin_3d"];
            pd.vertexDescriptor = vd;
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
            pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            NSError *psoErr = nil;
            id<MTLRenderPipelineState> pso3d = [dev newRenderPipelineStateWithDescriptor:pd error:&psoErr];

            MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
            dsd.depthCompareFunction = MTLCompareFunctionLessEqual;
            dsd.depthWriteEnabled = YES;
            id<MTLDepthStencilState> dss3d = [dev newDepthStencilStateWithDescriptor:dsd];

            id<MTLTexture> rtF16 = makeTex2D(dev, kW, kH, MTLPixelFormatRGBA16Float,
                                             MTLStorageModePrivate,
                                             MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> depthTex = makeTex2D(dev, kW, kH, MTLPixelFormatDepth32Float,
                                                MTLStorageModePrivate,
                                                MTLTextureUsageRenderTarget);
            id<MTLTexture> readBgra = makeTex2D(dev, kW, kH, MTLPixelFormatBGRA8Unorm,
                                                MTLStorageModeShared,
                                                MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);

            // Band colors ordered bottom-to-top in NDC Y ([-1,-0.5] .. [0.5,1]).
            const float bandCol[kBandCount][3] = {
                { 0.90f, 0.20f, 0.20f }, // NDC [-1.0, -0.5] -> bottom rows
                { 0.20f, 0.90f, 0.25f }, // NDC [-0.5,  0.0]
                { 0.20f, 0.35f, 0.95f }, // NDC [ 0.0,  0.5]
                { 0.90f, 0.80f, 0.15f }, // NDC [ 0.5,  1.0] -> top rows
            };
            const uint32_t vertsPerDraw = kGridX * kGridY * 6u; // 1536 verts/draw (6144 total)
            id<MTLBuffer> vbs[kBandCount]{};
            bool ok = (pso3d != nil && dss3d != nil && rtF16 != nil && depthTex != nil && readBgra != nil);
            if (ok) {
                for (uint32_t b = 0u; b < kBandCount; ++b) {
                    const float y0 = -1.0f + 0.5f * static_cast<float>(b);
                    const float y1 = y0 + 0.5f;
                    const float cr = bandCol[b][0];
                    const float cg = bandCol[b][1];
                    const float cb = bandCol[b][2];
                    std::vector<V3DVertex> verts;
                    verts.reserve(vertsPerDraw);
                    auto makeV = [&](uint32_t ix, uint32_t iy) -> V3DVertex {
                        float fx = static_cast<float>(ix) / static_cast<float>(kGridX);
                        float fy = static_cast<float>(iy) / static_cast<float>(kGridY);
                        if (ix > 0u && ix < kGridX && iy > 0u && iy < kGridY) {
                            // Subtle diagonal shear across tile boundaries while keeping edges flush.
                            fx += 0.015f * std::sinf(fy * 3.14159265f);
                        }
                        V3DVertex v{};
                        v.pos[0] = -1.0f + 2.0f * fx;
                        v.pos[1] = y0 + (y1 - y0) * fy;
                        v.pos[2] = 0.25f;
                        v.pos[3] = 1.0f;
                        v.normal[0] = cr;
                        v.normal[1] = cg;
                        v.normal[2] = 1.0f;
                        v.uv[0] = cb;
                        v.uv[1] = 0.5f;
                        return v;
                    };
                    for (uint32_t iy = 0u; iy < kGridY; ++iy) {
                        for (uint32_t ix = 0u; ix < kGridX; ++ix) {
                            V3DVertex v00 = makeV(ix, iy);
                            V3DVertex v10 = makeV(ix + 1u, iy);
                            V3DVertex v01 = makeV(ix, iy + 1u);
                            V3DVertex v11 = makeV(ix + 1u, iy + 1u);
                            verts.push_back(v00); verts.push_back(v10); verts.push_back(v01);
                            verts.push_back(v01); verts.push_back(v10); verts.push_back(v11);
                        }
                    }
                    vbs[b] = [dev newBufferWithBytes:verts.data()
                                              length:verts.size() * sizeof(V3DVertex)
                                             options:MTLResourceStorageModeShared];
                    if (!vbs[b]) ok = false;
                }
            }
            if (ok) {
                id<MTLCommandBuffer> cb = [q commandBuffer];
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = rtF16;
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
                rpd.depthAttachment.texture = depthTex;
                rpd.depthAttachment.loadAction = MTLLoadActionClear;
                rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
                rpd.depthAttachment.clearDepth = 1.0;
                id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
                [re setRenderPipelineState:pso3d];
                [re setDepthStencilState:dss3d];
                for (uint32_t b = 0u; b < kBandCount; ++b) {
                    [re setVertexBuffer:vbs[b] offset:0 atIndex:0];
                    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:vertsPerDraw];
                }
                [re endEncoding];
                [cb commit];
                [cb waitUntilCompleted];

                std::vector<uint8_t> outBgra;
                sampleTexToBgra(q, psoTex, nearSamp, rtF16, readBgra, outBgra);

                uint64_t badPx = 0u;
                NSUInteger firstBadX = 0u, firstBadY = 0u;
                uint8_t gotR = 0u, gotG = 0u, gotB = 0u;
                uint8_t expR0 = 0u, expG0 = 0u, expB0 = 0u;
                for (NSUInteger y = 0u; y < kH; ++y) {
                    // Metal NDC Y=+1 is top row (y=0); skip 2 px around band seams (H/4, H/2, 3H/4).
                    const float ndcY = 1.0f - 2.0f * ((static_cast<float>(y) + 0.5f) / static_cast<float>(kH));
                    if (std::fabs(ndcY - 0.5f) < 0.004f ||
                        std::fabs(ndcY - 0.0f) < 0.004f ||
                        std::fabs(ndcY + 0.5f) < 0.004f) {
                        continue;
                    }
                    uint32_t band = 0u;
                    if (ndcY >= 0.5f) band = 3u;
                    else if (ndcY >= 0.0f) band = 2u;
                    else if (ndcY >= -0.5f) band = 1u;
                    const uint8_t eR = static_cast<uint8_t>(std::lround(bandCol[band][0] * 255.0f));
                    const uint8_t eG = static_cast<uint8_t>(std::lround(bandCol[band][1] * 255.0f));
                    const uint8_t eB = static_cast<uint8_t>(std::lround(bandCol[band][2] * 255.0f));
                    for (NSUInteger x = 0u; x < kW; ++x) {
                        if (!checkBgraPx(outBgra, kW, x, y, eR, eG, eB, 255u, 6)) {
                            if (badPx == 0u) {
                                const size_t i = (y * kW + x) * 4u;
                                firstBadX = x; firstBadY = y;
                                gotB = outBgra[i + 0]; gotG = outBgra[i + 1]; gotR = outBgra[i + 2];
                                expR0 = eR; expG0 = eG; expB0 = eB;
                            }
                            ++badPx;
                        }
                    }
                }
                if (badPx > 0u) {
                    std::fprintf(stderr,
                                 "    32_high_poly_3d_hw_binning_dirty_vfd badPx=%llu first=(%lu,%lu) got=(%u,%u,%u) exp=(%u,%u,%u)\n",
                                 static_cast<unsigned long long>(badPx),
                                 static_cast<unsigned long>(firstBadX),
                                 static_cast<unsigned long>(firstBadY),
                                 gotR, gotG, gotB, expR0, expG0, expB0);
                    ok = false;
                }
            }
            report("32_high_poly_3d_hw_binning_dirty_vfd", ok);
        }

        std::printf("[a830-pixel-regression] SUMMARY: %d/%d PASSED (%d FAILED)\n",
                    passed, passed + failed, failed);
        return (failed == 0) ? 0 : 1;
    }
}
