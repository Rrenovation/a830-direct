// SPDX-License-Identifier: MIT
//
// a830_screenshot_ios.mm -- Buttonless on-device live scanout screenshot tool
// for REDMI K90 (iOS 26 / A830DirectMetal / SM8750 DPU 12.0).
//
// Works transparently for BOTH:
//   - UBWC 5.0 compressed direct scanout (`a830_ubwc5=1`):
//       Reads active scanout IOSurface ID from `kern.annibale.fb_scanout_info`,
//       looks up the IOSurface via `IOSurfaceLookup(sid)`, wraps it in a read-only
//       MTLTexture (automatically adopting kernel authoritative `layout_modifier`
//       UBWC5 without clearing or mutating it), and issues a single Adreno 830
//       hardware A2D blit (`UBWC5 -> Linear`) into a shared linear texture.
//   - Linear / L10R / two-plane / boot splash scanout (`a830_ubwc5=0`):
//       Reads `kern.annibale.fb_snapshot` directly.
//
// Outputs either standard 24-bit RGB PNG (zlib level 3, ~200-450 KB for fast
// USB transfer via outbox or usbmux) or `shotraw.py`-compatible `.raw` + `.raw.json`.
//
// Hard-gate compliant: zero ObjC exception blocks, zero UIKit/CoreGraphics dependencies.

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>

#include <arpa/inet.h>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/sysctl.h>
#include <unistd.h>
#include <vector>
#include <zlib.h>

namespace {

constexpr uint32_t kFbSnapshotMagic    = 0x4630394bu; // 'K90F' LE
constexpr uint32_t kFbScanoutInfoMagic = 0x4930394bu; // 'K90I' LE
constexpr uint32_t kFourccBgra         = 0x42475241u; // 'BGRA'
constexpr uint32_t kFourccL10r         = 0x6c313072u; // 'l10r'

struct FbSnapshotHdr {
    uint32_t magic;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;
    uint32_t byte_count;
};

struct FbScanoutInfo {
    uint32_t magic;
    uint32_t sid;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;
    uint32_t ubwc5_active;
    uint32_t under_sid;
};

static const char *formatName(uint32_t fourcc) {
    return (fourcc == kFourccL10r) ? "l10r" : "bgra";
}

static bool queryScanoutInfo(FbScanoutInfo &out) {
    std::memset(&out, 0, sizeof(out));
    size_t sz = sizeof(out);
    if (sysctlbyname("kern.annibale.fb_scanout_info", &out, &sz, nullptr, 0) != 0) {
        return false;
    }
    return (sz == sizeof(out) && out.magic == kFbScanoutInfoMagic);
}

static bool captureViaFbSnapshot(std::vector<uint8_t> &outPixels,
                                 uint32_t &outW, uint32_t &outH,
                                 uint32_t &outStride, uint32_t &outFmt) {
    size_t sz = 0;
    if (sysctlbyname("kern.annibale.fb_snapshot", nullptr, &sz, nullptr, 0) != 0 ||
        sz <= sizeof(FbSnapshotHdr)) {
        return false;
    }
    std::vector<uint8_t> buf(sz);
    if (sysctlbyname("kern.annibale.fb_snapshot", buf.data(), &sz, nullptr, 0) != 0 ||
        sz <= sizeof(FbSnapshotHdr)) {
        return false;
    }
    FbSnapshotHdr hdr{};
    std::memcpy(&hdr, buf.data(), sizeof(hdr));
    if (hdr.magic != kFbSnapshotMagic || hdr.width == 0 || hdr.height == 0 ||
        hdr.stride < hdr.width * 4u ||
        sizeof(FbSnapshotHdr) + static_cast<size_t>(hdr.byte_count) > sz ||
        static_cast<size_t>(hdr.stride) * static_cast<size_t>(hdr.height) > hdr.byte_count) {
        return false;
    }
    outW = hdr.width;
    outH = hdr.height;
    outStride = hdr.stride;
    outFmt = (hdr.format == kFourccL10r) ? kFourccL10r : kFourccBgra;
    outPixels.assign(buf.begin() + sizeof(FbSnapshotHdr),
                     buf.begin() + sizeof(FbSnapshotHdr) +
                         static_cast<size_t>(hdr.stride) * static_cast<size_t>(hdr.height));
    return true;
}

static bool captureViaMetalIOSurface(uint32_t sid,
                                     uint32_t hintFmt,
                                     std::vector<uint8_t> &outPixels,
                                     uint32_t &outW, uint32_t &outH,
                                     uint32_t &outStride, uint32_t &outFmt) {
    if (sid == 0u) return false;
    IOSurfaceRef surf = IOSurfaceLookup(sid);
    if (!surf) {
        std::fprintf(stderr, "a830-screenshot: IOSurfaceLookup(sid=%u) returned NULL\n", sid);
        return false;
    }

    const uint32_t w = static_cast<uint32_t>(IOSurfaceGetWidth(surf));
    const uint32_t h = static_cast<uint32_t>(IOSurfaceGetHeight(surf));
    const OSType surfFmt = IOSurfaceGetPixelFormat(surf);
    const uint32_t effFmt = (surfFmt == kFourccL10r || hintFmt == kFourccL10r) ? kFourccL10r : kFourccBgra;
    const MTLPixelFormat mtlFmt = (effFmt == kFourccL10r) ? MTLPixelFormatBGR10A2Unorm : MTLPixelFormatBGRA8Unorm;

    if (w == 0u || h == 0u) {
        CFRelease(surf);
        std::fprintf(stderr, "a830-screenshot: sid=%u has invalid dims %ux%u\n", sid, w, h);
        return false;
    }

    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) {
        CFRelease(surf);
        std::fprintf(stderr, "a830-screenshot: MTLCreateSystemDefaultDevice() failed\n");
        return false;
    }
    id<MTLCommandQueue> queue = [dev newCommandQueue];
    if (!queue) {
        CFRelease(surf);
        std::fprintf(stderr, "a830-screenshot: newCommandQueue failed\n");
        return false;
    }

    // Wrap live scanout IOSurface read-only (ShaderRead).
    // A830DirectMetal adopts the kernel's authoritative layout_modifier (UBWC5 or Linear)
    // without clearing or mutating the active scanout backing.
    MTLTextureDescriptor *srcDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:mtlFmt
                                                                                       width:w
                                                                                      height:h
                                                                                   mipmapped:NO];
    srcDesc.usage = MTLTextureUsageShaderRead;
    srcDesc.storageMode = MTLStorageModeShared;

    id<MTLTexture> srcTex = [dev newTextureWithDescriptor:srcDesc iosurface:surf plane:0];
    CFRelease(surf);
    if (!srcTex) {
        std::fprintf(stderr, "a830-screenshot: newTextureWithDescriptor(sid=%u) failed\n", sid);
        return false;
    }

    // Shared linear destination texture (64B-aligned pitch for Adreno 830 hardware A2D blit).
    MTLTextureDescriptor *dstDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:mtlFmt
                                                                                       width:w
                                                                                      height:h
                                                                                   mipmapped:NO];
    dstDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    dstDesc.storageMode = MTLStorageModeShared;

    id<MTLTexture> dstTex = [dev newTextureWithDescriptor:dstDesc];
    if (!dstTex) {
        std::fprintf(stderr, "a830-screenshot: failed to allocate linear destination texture %ux%u\n", w, h);
        return false;
    }

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:srcTex
              sourceSlice:0
              sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(w, h, 1)
                toTexture:dstTex
         destinationSlice:0
         destinationLevel:0
        destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    if (cb.status == MTLCommandBufferStatusError) {
        std::fprintf(stderr, "a830-screenshot: GPU A2D blit failed (status=%lu)\n",
                     static_cast<unsigned long>(cb.status));
        return false;
    }

    const uint32_t linearStride = w * 4u;
    outPixels.resize(static_cast<size_t>(linearStride) * static_cast<size_t>(h));
    [dstTex getBytes:outPixels.data()
         bytesPerRow:linearStride
          fromRegion:MTLRegionMake2D(0, 0, w, h)
         mipmapLevel:0];

    outW = w;
    outH = h;
    outStride = linearStride;
    outFmt = effFmt;
    return true;
}

static void appendBe32(std::vector<uint8_t> &dst, uint32_t v) {
    dst.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    dst.push_back(static_cast<uint8_t>(v & 0xFFu));
}

static void appendPngChunk(std::vector<uint8_t> &out, const char type[4],
                           const uint8_t *data, size_t len) {
    appendBe32(out, static_cast<uint32_t>(len));
    const size_t typePos = out.size();
    out.insert(out.end(), type, type + 4);
    if (len > 0 && data) {
        out.insert(out.end(), data, data + len);
    }
    uLong crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, out.data() + typePos, static_cast<uInt>(4 + len));
    appendBe32(out, static_cast<uint32_t>(crc));
}

static bool writeFileAtomic(const std::string &path, const uint8_t *data, size_t len) {
    const std::string tmp = path + ".tmp";
    FILE *fp = std::fopen(tmp.c_str(), "wb");
    if (!fp) {
        std::fprintf(stderr, "a830-screenshot: fopen(%s) failed: %s\n", tmp.c_str(), std::strerror(errno));
        return false;
    }
    const size_t written = (len > 0) ? std::fwrite(data, 1, len, fp) : 0;
    const int flushErr = std::fflush(fp);
    const int closeErr = std::fclose(fp);
    if (written != len || flushErr != 0 || closeErr != 0) {
        ::unlink(tmp.c_str());
        std::fprintf(stderr, "a830-screenshot: write failed for %s\n", tmp.c_str());
        return false;
    }
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        ::unlink(tmp.c_str());
        std::fprintf(stderr, "a830-screenshot: rename(%s -> %s) failed: %s\n",
                     tmp.c_str(), path.c_str(), std::strerror(errno));
        return false;
    }
    return true;
}

static bool writePng(const std::string &path,
                     const uint8_t *pixels, uint32_t w, uint32_t h,
                     uint32_t stride, uint32_t fmt) {
    const size_t scanlineLen = 1u + static_cast<size_t>(w) * 3u;
    std::vector<uint8_t> raw(scanlineLen * static_cast<size_t>(h));

    if (fmt == kFourccL10r) {
        for (uint32_t y = 0; y < h; ++y) {
            const uint32_t *src = reinterpret_cast<const uint32_t *>(pixels + static_cast<size_t>(y) * stride);
            uint8_t *dst = raw.data() + static_cast<size_t>(y) * scanlineLen;
            dst[0] = 0u; // PNG filter: None
            uint8_t *rgb = dst + 1;
            for (uint32_t x = 0; x < w; ++x) {
                const uint32_t px = src[x];
                const uint32_t b10 = px & 0x3FFu;
                const uint32_t g10 = (px >> 10) & 0x3FFu;
                const uint32_t r10 = (px >> 20) & 0x3FFu;
                rgb[3u * x + 0u] = static_cast<uint8_t>((r10 * 255u + 511u) / 1023u);
                rgb[3u * x + 1u] = static_cast<uint8_t>((g10 * 255u + 511u) / 1023u);
                rgb[3u * x + 2u] = static_cast<uint8_t>((b10 * 255u + 511u) / 1023u);
            }
        }
    } else {
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t *src = pixels + static_cast<size_t>(y) * stride;
            uint8_t *dst = raw.data() + static_cast<size_t>(y) * scanlineLen;
            dst[0] = 0u; // PNG filter: None
            uint8_t *rgb = dst + 1;
            for (uint32_t x = 0; x < w; ++x) {
                rgb[3u * x + 0u] = src[4u * x + 2u];
                rgb[3u * x + 1u] = src[4u * x + 1u];
                rgb[3u * x + 2u] = src[4u * x + 0u];
            }
        }
    }

    uLongf compCap = compressBound(static_cast<uLong>(raw.size()));
    std::vector<uint8_t> comp(compCap);
    // Level 3 gives fast ~50 ms ARM64 compression with ~200-450 KB typical UI PNGs.
    const int zrc = compress2(comp.data(), &compCap, raw.data(), static_cast<uLong>(raw.size()), 3);
    if (zrc != Z_OK) {
        std::fprintf(stderr, "a830-screenshot: zlib compress2 failed (rc=%d)\n", zrc);
        return false;
    }

    std::vector<uint8_t> png;
    png.reserve(64u + compCap);
    static const uint8_t kPngSig[8] = { 0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au };
    png.insert(png.end(), kPngSig, kPngSig + 8);

    uint8_t ihdr[13];
    ihdr[0] = static_cast<uint8_t>((w >> 24) & 0xFFu);
    ihdr[1] = static_cast<uint8_t>((w >> 16) & 0xFFu);
    ihdr[2] = static_cast<uint8_t>((w >> 8) & 0xFFu);
    ihdr[3] = static_cast<uint8_t>(w & 0xFFu);
    ihdr[4] = static_cast<uint8_t>((h >> 24) & 0xFFu);
    ihdr[5] = static_cast<uint8_t>((h >> 16) & 0xFFu);
    ihdr[6] = static_cast<uint8_t>((h >> 8) & 0xFFu);
    ihdr[7] = static_cast<uint8_t>(h & 0xFFu);
    ihdr[8] = 8u;  // bit depth
    ihdr[9] = 2u;  // color type: RGB
    ihdr[10] = 0u; // compression
    ihdr[11] = 0u; // filter
    ihdr[12] = 0u; // interlace
    appendPngChunk(png, "IHDR", ihdr, sizeof(ihdr));
    appendPngChunk(png, "IDAT", comp.data(), static_cast<size_t>(compCap));
    appendPngChunk(png, "IEND", nullptr, 0);

    return writeFileAtomic(path, png.data(), png.size());
}

static bool writeRawAndSidecar(const std::string &path,
                               const uint8_t *pixels, uint32_t w, uint32_t h,
                               uint32_t stride, uint32_t fmt) {
    const size_t total = static_cast<size_t>(stride) * static_cast<size_t>(h);
    if (!writeFileAtomic(path, pixels, total)) return false;

    char json[256];
    const int n = std::snprintf(json, sizeof(json),
                                "{\"width\": %u, \"height\": %u, \"stride\": %u, \"format\": \"%s\"}\n",
                                w, h, stride, formatName(fmt));
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(json)) return false;
    return writeFileAtomic(path + ".json", reinterpret_cast<const uint8_t *>(json), static_cast<size_t>(n));
}

static void printUsage() {
    std::fprintf(stderr,
                 "usage: a830-screenshot [--info] [--sid ID] [--png OUT.png | --raw OUT.raw | OUT.png]\n");
}

} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        bool infoOnly = false;
        bool rawMode = false;
        uint32_t explicitSid = 0u;
        std::string outPath;

        for (int i = 1; i < argc; ++i) {
            if (std::strcmp(argv[i], "--info") == 0) {
                infoOnly = true;
            } else if (std::strcmp(argv[i], "--raw") == 0 && i + 1 < argc) {
                rawMode = true;
                outPath = argv[++i];
            } else if (std::strcmp(argv[i], "--png") == 0 && i + 1 < argc) {
                rawMode = false;
                outPath = argv[++i];
            } else if (std::strcmp(argv[i], "--sid") == 0 && i + 1 < argc) {
                explicitSid = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 0));
            } else if (argv[i][0] == '-') {
                printUsage();
                return 2;
            } else {
                outPath = argv[i];
            }
        }

        FbScanoutInfo info{};
        const bool haveInfo = queryScanoutInfo(info);
        if (infoOnly) {
            if (!haveInfo) {
                std::fprintf(stderr, "a830-screenshot: kern.annibale.fb_scanout_info unavailable (%s)\n",
                             std::strerror(errno));
                return 1;
            }
            std::printf("a830-screenshot: sid=%u width=%u height=%u stride=%u format=%s ubwc5=%u under_sid=%u\n",
                        info.sid, info.width, info.height, info.stride,
                        formatName(info.format), info.ubwc5_active, info.under_sid);
            return 0;
        }

        if (outPath.empty()) {
            printUsage();
            return 2;
        }

        std::vector<uint8_t> pixels;
        uint32_t w = 0u, h = 0u, stride = 0u, fmt = kFourccBgra;
        const char *modeStr = "fb_snapshot";

        if (explicitSid != 0u) {
            modeStr = "metal_iosurface_sid";
            if (!captureViaMetalIOSurface(explicitSid, haveInfo ? info.format : kFourccBgra,
                                          pixels, w, h, stride, fmt)) {
                return 1;
            }
        } else if (haveInfo && info.ubwc5_active != 0u && info.sid != 0u) {
            modeStr = "metal_ubwc5_a2d";
            if (!captureViaMetalIOSurface(info.sid, info.format, pixels, w, h, stride, fmt)) {
                return 1;
            }
        } else {
            if (!captureViaFbSnapshot(pixels, w, h, stride, fmt)) {
                if (haveInfo && info.sid != 0u) {
                    modeStr = "metal_iosurface_fallback";
                    if (!captureViaMetalIOSurface(info.sid, info.format, pixels, w, h, stride, fmt)) {
                        return 1;
                    }
                } else {
                    std::fprintf(stderr, "a830-screenshot: capture failed (fb_snapshot errno=%d)\n", errno);
                    return 1;
                }
            }
        }

        const bool ok = rawMode
            ? writeRawAndSidecar(outPath, pixels.data(), w, h, stride, fmt)
            : writePng(outPath, pixels.data(), w, h, stride, fmt);
        if (!ok) return 1;

        std::printf("a830-screenshot: mode=%s sid=%u %ux%u fmt=%s ubwc5=%u -> %s\n",
                    modeStr, explicitSid ? explicitSid : info.sid,
                    w, h, formatName(fmt), info.ubwc5_active, outPath.c_str());
        return 0;
    }
}
