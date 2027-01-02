// SPDX-License-Identifier: MIT
// A830DirectMetalBlitEncoder buffer/texture copies, mipmaps and UBWC compression.
#include "A830MetalResources.h"
#include "A830MetalQueue.h"
#include "A830MetalEncoders.h"
#include "a830_gen8_regs.hpp"

static void a830DbgLogBlitOp(const char *op, A830DirectMetalTexture *st, A830DirectMetalTexture *dt,
                             uint32_t sx, uint32_t sy, uint32_t w, uint32_t h,
                             uint32_t srcL, uint32_t dstL, uint32_t dx, uint32_t dy) {
    const A830DirectMetalTexture *ft = dt ? dt : st;
    const A830TextureBacking *fbk = ft ? ft->_backing : nil;
    const uint32_t sid = (fbk && fbk->_iosurface) ? IOSurfaceGetID(fbk->_iosurface) : 0u;
    if (ft && !a830DbgMatchFilter(static_cast<uint32_t>(ft->_width), static_cast<uint32_t>(ft->_height), sid)) return;
    auto info = [](A830DirectMetalTexture *t, uint32_t &fmt, uint32_t &tile, uint32_t &ubwc, uint32_t &wsid) {
        fmt = tile = ubwc = wsid = 0u;
        if (!t) return;
        fmt = static_cast<uint32_t>(t->_pixelFormat);
        tile = (t->_backing->_layout.tile_mode == A830_TILE_6_3) ? 1u : 0u;
        ubwc = t->_backing->_layout.ubwc ? 1u : 0u;
        wsid = t->_backing->_iosurface ? IOSurfaceGetID(t->_backing->_iosurface) : 0u;
    };
    uint32_t sf, stl, sub, ssid, df, dtl, dub, dsid;
    info(st, sf, stl, sub, ssid); info(dt, df, dtl, dub, dsid);
    a830LogDiag("[A830-BLIT] pid=%d op=%s src=%ux%u/f%u/t%u/u%u/s%u dst=%ux%u/f%u/t%u/u%u/s%u region=(%u,%u %ux%u) srcL=%u dstL=%u dst=(%u,%u)",
        static_cast<int>(getpid()), op,
        st ? (unsigned)st->_width : 0u, st ? (unsigned)st->_height : 0u, sf, stl, sub, ssid,
        dt ? (unsigned)dt->_width : 0u, dt ? (unsigned)dt->_height : 0u, df, dtl, dub, dsid,
        sx, sy, w, h, srcL, dstL, dx, dy);
}
#define A830_BLIT_TRACE(...) do { if (__builtin_expect(gA830TraceFilter.active || ((a830RuntimeCtrlFlags(a830QueueStat(a830CmdBufQueue(_cmdBuf))) & A830_CTRL_LOG_BLIT) != 0u), 0)) a830DbgLogBlitOp(__VA_ARGS__); } while (0)

@implementation A830DirectMetalBlitEncoder

+ (void)initialize {
    a830InitDebugConfig();
    if (self == [A830DirectMetalBlitEncoder class]) {
        attachProtocolIfPresent(self, "MTLBlitCommandEncoder");
        attachProtocolIfPresent(self, "MTLCommandEncoder");
    }
}

- (instancetype)initWithA830CommandBuffer:(A830DirectMetalCommandBuffer *)cmdBuf {
    self = [super initWithCommandBuffer:reinterpret_cast<id<MTLCommandBuffer>>(cmdBuf)];
    if (!self) return nil;
    _cmdBuf = cmdBuf;
    return self;
}

- (id<MTLDevice>)device { return [_cmdBuf device]; }

- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value {
    if (_ended || !buffer || range.length == 0) return;
    A830DirectMetalBuffer *b = reinterpret_cast<A830DirectMetalBuffer *>(buffer);
    [_cmdBuf retainResourceIfNeeded:b];
    const uint64_t va = [b a830Iova] + range.location;
    if ((va & 3ULL) == 0ULL && (range.length & 3u) == 0u) {
        const A830DirectIb1Ops ops = a830CmdBufDirectIb1Ops(_cmdBuf);
        if (a830_blit_emit_mem_fill(&ops, va, range.length, value) != A830_EMIT_OK) {
            [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                detail:@"A830DirectMetal direct fillBuffer failed"];
            return;
        }
        a830CmdBufMarkGpuWrite(_cmdBuf);
    } else if ([b contents] && range.location + range.length <= [b length]) {
        std::memset(reinterpret_cast<uint8_t *>([b contents]) + range.location, value, range.length);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
}

- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)srcOff
              toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dstOff
                  size:(NSUInteger)size {
    if (_ended || !src || !dst || size == 0) return;
    A830DirectMetalBuffer *sb = reinterpret_cast<A830DirectMetalBuffer *>(src);
    A830DirectMetalBuffer *db = reinterpret_cast<A830DirectMetalBuffer *>(dst);
    [_cmdBuf retainResourceIfNeeded:sb];
    [_cmdBuf retainResourceIfNeeded:db];
    const uint64_t sva = [sb a830Iova] + srcOff;
    const uint64_t dva = [db a830Iova] + dstOff;
    if ((sva & 3ULL) == 0ULL && (dva & 3ULL) == 0ULL && (size & 3u) == 0u) {
        const A830DirectIb1Ops ops = a830CmdBufDirectIb1Ops(_cmdBuf);
        if (a830_blit_emit_mem_copy(&ops, sva, dva, size) != A830_EMIT_OK) {
            [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                detail:@"A830DirectMetal direct copyBuffer failed"];
            return;
        }
        a830CmdBufMarkGpuWrite(_cmdBuf);
    } else if ([sb contents] && [db contents] && srcOff + size <= [sb length] && dstOff + size <= [db length]) {
        std::memcpy(reinterpret_cast<uint8_t *>([db contents]) + dstOff,
                    reinterpret_cast<const uint8_t *>([sb contents]) + srcOff, size);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
}

- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)srcOff
     sourceBytesPerRow:(NSUInteger)srcBpr sourceBytesPerImage:(NSUInteger)srcBpi
            sourceSize:(MTLSize)size
             toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)dstSlice
      destinationLevel:(NSUInteger)dstLevel destinationOrigin:(MTLOrigin)dstOrig
               options:(MTLBlitOption)options {
    (void)srcBpi; (void)options;
    if (_ended || !src || !dst || size.width == 0 || size.height == 0) return;
    A830DirectMetalBuffer *sb = reinterpret_cast<A830DirectMetalBuffer *>(src);
    A830DirectMetalTexture *dt = reinterpret_cast<A830DirectMetalTexture *>(dst);
    A830TextureBacking *dbk = dt->_backing;
    const uint64_t dtBaseIova = [dt a830BaseIova];
    const uint64_t dtBaseSize = [dt a830BaseSize];
    if (dtBaseIova == 0ULL) return;
    const uint32_t lvlW = (dt->_width >> dstLevel) ? static_cast<uint32_t>(dt->_width >> dstLevel) : 1u;
    const uint32_t lvlH = (dt->_height >> dstLevel) ? static_cast<uint32_t>(dt->_height >> dstLevel) : 1u;
    const BOOL fullCover = (dstLevel == 0 && dstSlice == 0 && dstOrig.x == 0 && dstOrig.y == 0 &&
                            size.width == lvlW && size.height == lvlH &&
                            lvlW == dbk->_width && lvlH == dbk->_height);
    [dt a830PrepareWriteOnCommandBuffer:_cmdBuf
                          fullOverwrite:fullCover
                             canPromote:fullCover
                             loadAction:(fullCover ? MTLLoadActionDontCare : MTLLoadActionLoad)];
    [dt a830NoteGpuWriteOnCommandBuffer:_cmdBuf];
    [_cmdBuf retainResourceIfNeeded:sb];
    [_cmdBuf retainResourceIfNeeded:dt];

    uint32_t texPitch = [dt a830BasePitch];
    const uint64_t texOff = [dt a830OffsetForLevel:dstLevel slice:dstSlice outPitch:&texPitch];

    uint64_t srcVa  = [sb a830Iova] + srcOff;
    uint32_t effBpr = static_cast<uint32_t>(srcBpr);
    const uint64_t texVa = dtBaseIova + texOff;
    const BOOL srcUnalignedForA2d = ((srcVa & 63ULL) != 0ULL) || ((effBpr & 63u) != 0u);
    const BOOL texAlignedForA2d   = ((texVa & 63ULL) == 0ULL) && ((texPitch & 63u) == 0u);
    // CPU staging reads sb->_bo.cpuPtr: ensure prior GPU work submitted on this queue (even from
    // earlier command buffers) has retired. Zero syscall / zero wait when the queue is idle.
    if (srcUnalignedForA2d && texAlignedForA2d && size.height > 1 &&
        !a830CmdBufHasGpuWrites(_cmdBuf) && sb->_bo.cpuPtr != nullptr && sb->_device != nil) {
        A830DirectMetalCommandQueue *cq = [a830CmdBufQueue(_cmdBuf) canonicalPrimaryQueue];
        const uint64_t lastF = [cq lastSubmittedFence];
        if (lastF > 0ULL) {
            const uint64_t doneF = __atomic_load_n(&a830QueueStat(cq)->done_fence, __ATOMIC_ACQUIRE);
            if (doneF < lastF) {
                [cq waitForFenceSeq:lastF scheduledOnly:NO];
            }
        }
        // Pack unaligned CPU-shared buffer uploads into a 64B-aligned pooled staging buffer
        // so the GPU executes ONE ~50-dw A2D blit instead of hundreds/thousands of 1px row blits
        // (eliminates both UBWC5 16x4 macroblock row-RMW races and monster multi-10k-dw IB1s).
        uint32_t bw = 1u, bh = 1u, bbytes = pixelFormatBytesPerPixel(dt->_pixelFormat);
        a830FormatBlock(dt->_pixelFormat, &bw, &bh, &bbytes);
        const uint64_t blkW     = (bw > 1u) ? ((size.width + bw - 1u) / bw) : size.width;
        const uint64_t blkH     = (bh > 1u) ? ((size.height + bh - 1u) / bh) : size.height;
        const uint64_t rowBytes = blkW * bbytes;
        const uint32_t stgBpr   = static_cast<uint32_t>((rowBytes + 63ULL) & ~63ULL);
        const uint64_t stgBytes = static_cast<uint64_t>(stgBpr) * blkH;
        const uint64_t needSrc  = (blkH > 0ULL)
            ? (srcOff + (blkH - 1ULL) * static_cast<uint64_t>(effBpr) + rowBytes)
            : srcOff;
        if (rowBytes > 0ULL && rowBytes <= effBpr && stgBytes > 0ULL &&
            stgBytes <= (64ULL * 1024ULL * 1024ULL) && needSrc <= sb->_length) {
            uint64_t stgIova = 0ULL;
            void *stgCpu = nullptr;
            A830DirectMetalBuffer *stg = nil;
            if (stgBytes <= 262144ULL) {
                stgIova = [a830CmdBufQueue(_cmdBuf) allocScratchSlab:static_cast<uint32_t>(stgBytes)
                                                  outCpuPtr:&stgCpu
                                                   zeroInit:NO
                                                  forCmdBuf:_cmdBuf];
            }
            if (!stgIova || !stgCpu) {
                stg = [[A830DirectMetalBuffer alloc]
                    initWithDevice:sb->_device conn:sb->_conn ctxHandle:sb->_ctxHandle
                            length:static_cast<NSUInteger>(stgBytes)
                           options:MTLResourceStorageModeShared zeroInit:NO];
                if (stg) {
                    stgIova = stg->_bo.iova;
                    stgCpu  = stg->_bo.cpuPtr;
                }
            }
            if (stgIova != 0ULL && stgCpu != nullptr) {
                const uint8_t *sp = reinterpret_cast<const uint8_t *>(sb->_bo.cpuPtr) + srcOff;
                uint8_t *dp = reinterpret_cast<uint8_t *>(stgCpu);
                for (uint64_t r = 0ULL; r < blkH; ++r) {
                    std::memcpy(dp + r * stgBpr, sp + r * effBpr, static_cast<size_t>(rowBytes));
                }
                __atomic_thread_fence(__ATOMIC_RELEASE);
                if (stg) [_cmdBuf retainResourceIfNeeded:stg];
                srcVa  = stgIova;
                effBpr = stgBpr;
            }
        }
    }

    A830BufferTextureCopyPayload cp{};
    cp.buf_va            = srcVa;
    cp.tex_va            = texVa;
    cp.tex_size_bytes    = (dtBaseSize > texOff) ? (dtBaseSize - texOff) : 0ULL;
    cp.buf_bytes_per_row = effBpr;
    cp.tex_bytes_per_row = texPitch;
    cp.tex_width         = lvlW;
    cp.tex_height        = lvlH;
    cp.origin_x          = static_cast<uint32_t>(dstOrig.x);
    cp.origin_y          = static_cast<uint32_t>(dstOrig.y);
    cp.copy_width        = static_cast<uint32_t>(size.width);
    cp.copy_height       = static_cast<uint32_t>(size.height);
    cp.pixel_format      = dt->_nmPixelFormat;
    cp.tex_layout        = [dt a830EffectiveLayout];
    A830_BLIT_TRACE("B2T", nil, dt, static_cast<uint32_t>(dstOrig.x), static_cast<uint32_t>(dstOrig.y), static_cast<uint32_t>(size.width), static_cast<uint32_t>(size.height), 0u, static_cast<uint32_t>(dstLevel), static_cast<uint32_t>(dstOrig.x), static_cast<uint32_t>(dstOrig.y));
    const A830DirectIb1Ops ops = a830CmdBufDirectIb1Ops(_cmdBuf);
    if (a830_blit_emit_buf_tex(&ops, 1u, &cp) != A830_EMIT_OK) {
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                            detail:@"A830DirectMetal direct B2T blit failed"];
        return;
    }
    [_cmdBuf markDirtyRtIova:a830BackingBo(dbk).iova isDepth:NO];
    if ([dt a830IsGpuRotated]) {
        [dbk emitGpuRotateStoreOnCommandBuffer:_cmdBuf];
    }
}

- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)srcOff
     sourceBytesPerRow:(NSUInteger)srcBpr sourceBytesPerImage:(NSUInteger)srcBpi
            sourceSize:(MTLSize)size
             toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)dstSlice
      destinationLevel:(NSUInteger)dstLevel destinationOrigin:(MTLOrigin)dstOrig {
    [self copyFromBuffer:src sourceOffset:srcOff sourceBytesPerRow:srcBpr sourceBytesPerImage:srcBpi
              sourceSize:size toTexture:dst destinationSlice:dstSlice destinationLevel:dstLevel
       destinationOrigin:dstOrig options:MTLBlitOptionNone];
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)srcSlice
            sourceLevel:(NSUInteger)srcLevel sourceOrigin:(MTLOrigin)srcOrig sourceSize:(MTLSize)size
               toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dstOff
 destinationBytesPerRow:(NSUInteger)dstBpr destinationBytesPerImage:(NSUInteger)dstBpi
                options:(MTLBlitOption)options {
    (void)dstBpi; (void)options;
    if (_ended || !src || !dst || size.width == 0 || size.height == 0) return;
    A830DirectMetalTexture *st = reinterpret_cast<A830DirectMetalTexture *>(src);
    A830DirectMetalBuffer *db = reinterpret_cast<A830DirectMetalBuffer *>(dst);
    A830TextureBacking *sbk = a830TexBacking(st);
    const uint64_t stBaseIova = [st a830BaseIova];
    const uint64_t stBaseSize = [st a830BaseSize];
    if (stBaseIova == 0ULL) return;
    [st a830PrepareGpuReadOnCommandBuffer:_cmdBuf];
    [_cmdBuf retainResourceIfNeeded:st];
    [_cmdBuf retainResourceIfNeeded:db];

    uint32_t texPitch = [st a830BasePitch];
    const uint64_t relOff = [st a830OffsetForLevel:srcLevel slice:srcSlice outPitch:&texPitch];
    uint64_t texVa    = stBaseIova + relOff;
    uint64_t texSz    = (stBaseSize > relOff) ? (stBaseSize - relOff) : 0ULL;
    uint32_t lvlW     = (a830TexWidth(st) >> srcLevel) ? static_cast<uint32_t>(a830TexWidth(st) >> srcLevel) : 1u;
    uint32_t lvlH     = (a830TexHeight(st) >> srcLevel) ? static_cast<uint32_t>(a830TexHeight(st) >> srcLevel) : 1u;
    const A830DirectIb1Ops ops = a830CmdBufDirectIb1Ops(_cmdBuf);
    if ([_cmdBuf isDirtyRtIova:a830BackingBo(sbk).iova] || [_cmdBuf isDirtyRtIova:texVa]) {
        if (a830_blit_emit_dirty_rt_barrier(&ops, a830CmdBufDirtyRtHasDepth(_cmdBuf) ? 1u : 0u, 1u) != A830_EMIT_OK) {
            [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                detail:@"A830DirectMetal T2B dirty-RT barrier failed"];
            return;
        }
        [_cmdBuf clearDirtyRts];
    }
    if ([st a830IsGpuRotated]) {
        // Inverse-rotate physical _physBo -> logical _bo, then read logical coordinates from _bo.
        [sbk emitGpuRotateLoadOnCommandBuffer:_cmdBuf];
        texVa = [st a830BaseIova] + [st a830OffsetForLevel:srcLevel slice:srcSlice outPitch:&texPitch];
    }

    A830BufferTextureCopyPayload cp{};
    cp.buf_va            = [db a830Iova] + dstOff;
    cp.tex_va            = texVa;
    cp.tex_size_bytes    = texSz;
    cp.buf_bytes_per_row = static_cast<uint32_t>(dstBpr);
    cp.tex_bytes_per_row = texPitch;
    cp.tex_width         = lvlW;
    cp.tex_height        = lvlH;
    cp.origin_x          = static_cast<uint32_t>(srcOrig.x);
    cp.origin_y          = static_cast<uint32_t>(srcOrig.y);
    cp.copy_width        = static_cast<uint32_t>(size.width);
    cp.copy_height       = static_cast<uint32_t>(size.height);
    cp.pixel_format      = st->_nmPixelFormat;
    cp.tex_layout        = [st a830EffectiveLayout];
    A830_BLIT_TRACE("T2B", st, nil, static_cast<uint32_t>(srcOrig.x), static_cast<uint32_t>(srcOrig.y), static_cast<uint32_t>(size.width), static_cast<uint32_t>(size.height), static_cast<uint32_t>(srcLevel), 0u, 0u, 0u);
    if (a830_blit_emit_buf_tex(&ops, 0u, &cp) != A830_EMIT_OK) {
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                            detail:@"A830DirectMetal direct T2B blit failed"];
        return;
    }
    a830CmdBufMarkGpuWrite(_cmdBuf);
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)srcSlice
            sourceLevel:(NSUInteger)srcLevel sourceOrigin:(MTLOrigin)srcOrig sourceSize:(MTLSize)size
               toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dstOff
 destinationBytesPerRow:(NSUInteger)dstBpr destinationBytesPerImage:(NSUInteger)dstBpi {
    [self copyFromTexture:src sourceSlice:srcSlice sourceLevel:srcLevel sourceOrigin:srcOrig sourceSize:size
                 toBuffer:dst destinationOffset:dstOff destinationBytesPerRow:dstBpr
 destinationBytesPerImage:dstBpi options:MTLBlitOptionNone];
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)srcSlice
            sourceLevel:(NSUInteger)srcLevel sourceOrigin:(MTLOrigin)srcOrig sourceSize:(MTLSize)size
              toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)dstSlice
       destinationLevel:(NSUInteger)dstLevel destinationOrigin:(MTLOrigin)dstOrig {
    if (_ended || !src || !dst || size.width == 0 || size.height == 0) return;
    A830DirectMetalTexture *st = reinterpret_cast<A830DirectMetalTexture *>(src);
    A830DirectMetalTexture *dt = reinterpret_cast<A830DirectMetalTexture *>(dst);
    A830TextureBacking *sbk = st->_backing;
    A830TextureBacking *dbk = dt->_backing;
    const uint64_t stBaseIova = [st a830BaseIova];
    const uint64_t dtBaseIova = [dt a830BaseIova];
    if (stBaseIova == 0ULL || dtBaseIova == 0ULL) return;
    const uint32_t dLvlW = (dt->_width >> dstLevel) ? static_cast<uint32_t>(dt->_width >> dstLevel) : 1u;
    const uint32_t dLvlH = (dt->_height >> dstLevel) ? static_cast<uint32_t>(dt->_height >> dstLevel) : 1u;
    const BOOL fullCover = (dstLevel == 0 && dstSlice == 0 && dstOrig.x == 0 && dstOrig.y == 0 &&
                            size.width == dLvlW && size.height == dLvlH &&
                            dLvlW == dbk->_width && dLvlH == dbk->_height);
    [st a830PrepareGpuReadOnCommandBuffer:_cmdBuf];
    [dt a830PrepareWriteOnCommandBuffer:_cmdBuf
                          fullOverwrite:fullCover
                             canPromote:fullCover
                             loadAction:(fullCover ? MTLLoadActionDontCare : MTLLoadActionLoad)];
    [dt a830NoteGpuWriteOnCommandBuffer:_cmdBuf];
    [_cmdBuf retainResourceIfNeeded:st];
    [_cmdBuf retainResourceIfNeeded:dt];

    uint32_t sPitch = [st a830BasePitch];
    uint32_t dPitch = [dt a830BasePitch];
    uint64_t sBase = stBaseIova + [st a830OffsetForLevel:srcLevel slice:srcSlice outPitch:&sPitch];
    const uint64_t dBase = dtBaseIova + [dt a830OffsetForLevel:dstLevel slice:dstSlice outPitch:&dPitch];
    uint16_t sLayout = [st a830EffectiveLayout];
    const uint16_t dLayout = [dt a830EffectiveLayout];
    uint32_t sLvlW = (st->_width >> srcLevel) ? static_cast<uint32_t>(st->_width >> srcLevel) : 1u;
    uint32_t sLvlH = (st->_height >> srcLevel) ? static_cast<uint32_t>(st->_height >> srcLevel) : 1u;
    if ([st a830IsGpuRotated]) {
        // Inverse-rotate physical _physBo -> logical _bo, then copy from logical _bo in logical coordinates.
        [sbk emitGpuRotateLoadOnCommandBuffer:_cmdBuf];
        sBase = [st a830BaseIova] + [st a830OffsetForLevel:srcLevel slice:srcSlice outPitch:&sPitch];
    }

    const BOOL alignedForA2d = ((sBase & 63ULL) == 0ULL && (dBase & 63ULL) == 0ULL &&
                                (sPitch & 63u) == 0u && (dPitch & 63u) == 0u);
    const BOOL cbCleanForCpuCopy = a830CmdBufIsCleanForCpuCopy(_cmdBuf);
    const A830DirectIb1Ops ops = a830CmdBufDirectIb1Ops(_cmdBuf);
    if (alignedForA2d &&
        ([_cmdBuf isDirtyRtIova:a830BackingBo(sbk).iova] || [_cmdBuf isDirtyRtIova:sBase])) {
        if (a830_blit_emit_dirty_rt_barrier(&ops, a830CmdBufDirtyRtHasDepth(_cmdBuf) ? 1u : 0u, 1u) != A830_EMIT_OK) {
            [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                detail:@"A830DirectMetal T2T dirty-RT barrier failed"];
            return;
        }
        [_cmdBuf clearDirtyRts];
    }

    A830_BLIT_TRACE("T2T", st, dt, static_cast<uint32_t>(srcOrig.x), static_cast<uint32_t>(srcOrig.y), static_cast<uint32_t>(size.width), static_cast<uint32_t>(size.height), static_cast<uint32_t>(srcLevel), static_cast<uint32_t>(dstLevel), static_cast<uint32_t>(dstOrig.x), static_cast<uint32_t>(dstOrig.y));
    if (alignedForA2d) {
        const bool isRect = (sLayout != A830_LAYOUT_LINEAR || dLayout != A830_LAYOUT_LINEAR ||
                             srcOrig.x != 0 || srcOrig.y != 0 || dstOrig.x != 0 || dstOrig.y != 0);
        if (a830_blit_emit_tex_copy_rot(&ops, sBase, dBase,
                                        isRect ? static_cast<uint32_t>(srcOrig.x) : 0u,
                                        isRect ? static_cast<uint32_t>(srcOrig.y) : 0u,
                                        isRect ? sLvlW : static_cast<uint32_t>(size.width),
                                        isRect ? sLvlH : static_cast<uint32_t>(size.height),
                                        isRect ? static_cast<uint32_t>(dstOrig.x) : 0u,
                                        isRect ? static_cast<uint32_t>(dstOrig.y) : 0u,
                                        isRect ? dLvlW : static_cast<uint32_t>(size.width),
                                        isRect ? dLvlH : static_cast<uint32_t>(size.height),
                                        static_cast<uint32_t>(size.width),
                                        static_cast<uint32_t>(size.height),
                                        sPitch, dPitch,
                                        st->_nmPixelFormat, dt->_nmPixelFormat,
                                        sLayout, dLayout,
                                        A830_A2D_ROTATE_0) != A830_EMIT_OK) {
            [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                detail:@"A830DirectMetal direct T2T blit failed"];
            return;
        }
        [_cmdBuf markDirtyRtIova:a830BackingBo(dbk).iova isDepth:NO];
        if ([dt a830IsGpuRotated]) {
            [dbk emitGpuRotateStoreOnCommandBuffer:_cmdBuf];
        }
    } else if (sLayout == A830_LAYOUT_LINEAR && dLayout == A830_LAYOUT_LINEAR &&
               [st a830BaseCpuPtr] && [dt a830BaseCpuPtr] &&
               ![st a830IsGpuRotated] && ![dt a830IsGpuRotated] && cbCleanForCpuCopy) {
        // CPU linear memcpy fallback for sub-64B-aligned copy: wait for prior in-flight GPU work on
        // this queue to retire first (zero syscall when queue is already idle).
        A830DirectMetalCommandQueue *cq = [a830CmdBufQueue(_cmdBuf) canonicalPrimaryQueue];
        const uint64_t lastF = [cq lastSubmittedFence];
        if (lastF > 0ULL && __atomic_load_n(&a830QueueStat(cq)->done_fence, __ATOMIC_ACQUIRE) < lastF) {
            [cq waitForFenceSeq:lastF scheduledOnly:NO];
        }
        const uint32_t sbpp = pixelFormatBytesPerPixel(st->_pixelFormat);
        const uint32_t dbpp = pixelFormatBytesPerPixel(dt->_pixelFormat);
        const uint8_t *sp = reinterpret_cast<const uint8_t *>([st a830BaseCpuPtr]) +
                            [st a830OffsetForLevel:srcLevel slice:srcSlice outPitch:&sPitch];
        uint8_t *dp = reinterpret_cast<uint8_t *>([dt a830BaseCpuPtr]) +
                      [dt a830OffsetForLevel:dstLevel slice:dstSlice outPitch:&dPitch];
        const size_t rowBytes = size.width * sbpp;
        for (NSUInteger y = 0; y < size.height; ++y) {
            std::memcpy(dp + (dstOrig.y + y) * dPitch + dstOrig.x * dbpp,
                        sp + (srcOrig.y + y) * sPitch + srcOrig.x * sbpp,
                        rowBytes);
        }
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        [_cmdBuf noteBackingCpuWriteback:dbk];
    } else {
        // Never silently drop an unsupported unaligned T2T copy.
        a830LogDiagOnce("[A830DirectMetal] T2T copy FAIL-FAST unhandled: sBase=0x%llx dBase=0x%llx sPitch=%u dPitch=%u sLay=%u dLay=%u sFmt=%u dFmt=%u src=(%u,%u %ux%u) dst=(%u,%u %ux%u)",
            static_cast<unsigned long long>(sBase), static_cast<unsigned long long>(dBase), sPitch, dPitch,
            static_cast<unsigned>(sLayout), static_cast<unsigned>(dLayout),
            static_cast<unsigned>(st->_nmPixelFormat), static_cast<unsigned>(dt->_nmPixelFormat),
            static_cast<unsigned>(srcOrig.x), static_cast<unsigned>(srcOrig.y),
            static_cast<unsigned>(size.width), static_cast<unsigned>(size.height),
            static_cast<unsigned>(dstOrig.x), static_cast<unsigned>(dstOrig.y),
            static_cast<unsigned>(size.width), static_cast<unsigned>(size.height));
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInvalidResource
                             detail:@"A830DirectMetal unhandled unaligned T2T blit"];
    }
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)srcSlice
            sourceLevel:(NSUInteger)srcLevel
              toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)dstSlice
       destinationLevel:(NSUInteger)dstLevel
             sliceCount:(NSUInteger)sliceCount levelCount:(NSUInteger)levelCount {
    if (_ended || !src || !dst || sliceCount == 0 || levelCount == 0) return;
    const NSUInteger srcW0 = src.width;
    const NSUInteger srcH0 = src.height;
    const NSUInteger dstW0 = dst.width;
    const NSUInteger dstH0 = dst.height;
    for (NSUInteger s = 0; s < sliceCount; ++s) {
        for (NSUInteger l = 0; l < levelCount; ++l) {
            const NSUInteger sLvl = srcLevel + l;
            const NSUInteger dLvl = dstLevel + l;
            const NSUInteger sw = (srcW0 >> sLvl) ? (srcW0 >> sLvl) : 1;
            const NSUInteger sh = (srcH0 >> sLvl) ? (srcH0 >> sLvl) : 1;
            const NSUInteger dw = (dstW0 >> dLvl) ? (dstW0 >> dLvl) : 1;
            const NSUInteger dh = (dstH0 >> dLvl) ? (dstH0 >> dLvl) : 1;
            const NSUInteger cw = (sw < dw) ? sw : dw;
            const NSUInteger ch = (sh < dh) ? sh : dh;
            [self copyFromTexture:src sourceSlice:(srcSlice + s) sourceLevel:sLvl
                     sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(cw, ch, 1)
                        toTexture:dst destinationSlice:(dstSlice + s) destinationLevel:dLvl
                destinationOrigin:MTLOriginMake(0, 0, 0)];
        }
    }
}

- (void)copyFromTexture:(id<MTLTexture>)src toTexture:(id<MTLTexture>)dst {
    if (_ended || !src || !dst) return;
    const NSUInteger sSlices = src.arrayLength * (src.textureType == MTLTextureTypeCube || src.textureType == MTLTextureTypeCubeArray ? 6 : 1);
    const NSUInteger dSlices = dst.arrayLength * (dst.textureType == MTLTextureTypeCube || dst.textureType == MTLTextureTypeCubeArray ? 6 : 1);
    const NSUInteger slices  = (sSlices < dSlices) ? sSlices : dSlices;
    const NSUInteger levels  = (src.mipmapLevelCount < dst.mipmapLevelCount) ? src.mipmapLevelCount : dst.mipmapLevelCount;
    [self copyFromTexture:src sourceSlice:0 sourceLevel:0
                toTexture:dst destinationSlice:0 destinationLevel:0
               sliceCount:(slices ? slices : 1) levelCount:(levels ? levels : 1)];
}

- (void)generateMipmapsForTexture:(id<MTLTexture>)texture {
    if (_ended || !texture) return;
    A830DirectMetalTexture *t = reinterpret_cast<A830DirectMetalTexture *>(texture);
    A830TextureBacking *tbk = t->_backing;
    const uint64_t baseIova = [t a830BaseIova];
    if (t->_mipmapLevelCount < 2 || baseIova == 0ULL) return;
    uint16_t mipFmt = t->_nmPixelFormat;
    // Map sRGB/packed single-channel variants unsupported by A2D mipgen to their linear equivalent
    if (mipFmt == A830_CB_FMT_R8_UNORM_SRGB) mipFmt = A830_CB_FMT_R8_UNORM;
    else if (mipFmt == A830_CB_FMT_RG8_UNORM_SRGB) mipFmt = A830_CB_FMT_RG8_UNORM;
    else if (mipFmt >= A830_CB_FMT_BC1_RGBA && mipFmt <= A830_CB_FMT_BGRG422) return; // Cannot mipgen compressed/422
    else if (mipFmt == A830_CB_FMT_B5G6R5_UNORM || mipFmt == A830_CB_FMT_A1BGR5_UNORM ||
             mipFmt == A830_CB_FMT_ABGR4_UNORM || mipFmt == A830_CB_FMT_BGR5A1_UNORM ||
             mipFmt == A830_CB_FMT_RGB9E5_FLOAT) return;
    [_cmdBuf retainResourceIfNeeded:t];
    const A830DirectIb1Ops ops = a830CmdBufDirectIb1Ops(_cmdBuf);
    if ([_cmdBuf isDirtyRtIova:a830BackingBo(tbk).iova]) {
        if (a830_blit_emit_dirty_rt_barrier(&ops, a830CmdBufDirtyRtHasDepth(_cmdBuf) ? 1u : 0u, 1u) != A830_EMIT_OK) {
            [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                detail:@"A830DirectMetal mipgen dirty-RT barrier failed"];
            return;
        }
        [_cmdBuf clearDirtyRts];
    }
    A830MipmapGenPayload mp{};
    mp.base_va          = baseIova;
    mp.total_size_bytes = [t a830BaseSize];
    mp.width0           = static_cast<uint32_t>(a830TexWidth(t));
    mp.height0          = static_cast<uint32_t>(a830TexHeight(t));
    mp.pitch0           = [t a830BasePitch];
    mp.layer_size_bytes = tbk->_hasMipLayout ? tbk->_mipLayout.layer_size_bytes : 0u;
    mp.pixel_format     = mipFmt;
    mp.layout           = A830_LAYOUT_LINEAR;
    mp.mip_levels       = static_cast<uint16_t>(t->_mipmapLevelCount);
    mp.array_layers     = static_cast<uint16_t>(t->_arrayLength ? t->_arrayLength : 1u);
    mp.pitchalign_shift = 6u;
    if (a830_blit_emit_mipgen(&ops, &mp) != A830_EMIT_OK) {
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                            detail:@"A830DirectMetal direct mipgen failed"];
        return;
    }
    [_cmdBuf markDirtyRtIova:a830BackingBo(tbk).iova isDepth:NO];
}

- (BOOL)a830CompressLinearTexture:(id<MTLTexture>)src toUbwc5Texture:(id<MTLTexture>)dst {
    if (_ended || !src || !dst) return NO;
    A830DirectMetalTexture *st = reinterpret_cast<A830DirectMetalTexture *>(src);
    A830DirectMetalTexture *dt = reinterpret_cast<A830DirectMetalTexture *>(dst);
    A830TextureBacking *dbk = dt->_backing;
    const uint64_t sIova = [st a830BaseIova];
    const uint64_t dIova = [dt a830BaseIova];
    const a830_surface_layout &dbkUbwc = dbk->_layout;
    if (!dbkUbwc.ubwc || !dbkUbwc.valid || sIova == 0ULL || dIova == 0ULL) {
        return NO;
    }
    const A830DirectIb1Ops ops = a830CmdBufDirectIb1Ops(_cmdBuf);
    if (a830_direct_settle_sysmem_end(&ops) != A830_EMIT_OK ||
        a830_blit_flush_uche_before_a2d(&ops) != A830_EMIT_OK) {
        return NO;
    }
    a830_pm4_stream_t *s = ops.ensure(ops.ctx, 128u);
    if (!s) return NO;
    a830::pm4::Pm4Writer w(s->words + s->word_count, s->word_capacity - s->word_count);
    if (!a830::gen8::emitA830A2dLinearToUbwc5(
            w,
            sIova,
            [st a830BasePitch],
            dIova,
            dbkUbwc,
            static_cast<uint32_t>(dt->_width),
            static_cast<uint32_t>(dt->_height))) {
        return NO;
    }
    s->word_count += w.dwordsWritten();
    *ops.ccu_color_dirty = 1u;
    ops.commit(ops.ctx);
    [_cmdBuf retainResourceIfNeeded:st];
    [_cmdBuf retainResourceIfNeeded:dt];
    return YES;
}

- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)tex { (void)tex; }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)tex slice:(NSUInteger)slice level:(NSUInteger)level { (void)tex; (void)slice; (void)level; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)tex { (void)tex; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)tex slice:(NSUInteger)slice level:(NSUInteger)level { (void)tex; (void)slice; (void)level; }
- (void)synchronizeResource:(id<MTLResource>)res { (void)res; __atomic_thread_fence(__ATOMIC_SEQ_CST); }
- (void)synchronizeTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice level:(NSUInteger)level { (void)tex; (void)slice; (void)level; __atomic_thread_fence(__ATOMIC_SEQ_CST); }
- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range { (void)buffer; (void)range; }
- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)source sourceRange:(NSRange)sourceRange
                      destination:(id<MTLIndirectCommandBuffer>)destination destinationIndex:(NSUInteger)destinationIndex {
    (void)source; (void)sourceRange; (void)destination; (void)destinationIndex;
}
- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)range { (void)icb; (void)range; }
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer atSampleIndex:(NSUInteger)sampleIndex withBarrier:(BOOL)barrier {
    (void)sampleBuffer; (void)sampleIndex; (void)barrier;
}
- (void)resolveCounters:(id<MTLCounterSampleBuffer>)sampleBuffer inRange:(NSRange)range
      destinationBuffer:(id<MTLBuffer>)destinationBuffer destinationOffset:(NSUInteger)destinationOffset {
    (void)sampleBuffer; (void)range; (void)destinationBuffer; (void)destinationOffset;
}
- (void)getTextureAccessCounters:(id<MTLTexture>)texture region:(MTLRegion)region mipLevel:(NSUInteger)mipLevel
                           slice:(NSUInteger)slice resetCounters:(BOOL)resetCounters
                  countersBuffer:(id<MTLBuffer>)countersBuffer countersBufferOffset:(NSUInteger)countersBufferOffset {
    (void)texture; (void)region; (void)mipLevel; (void)slice; (void)resetCounters; (void)countersBuffer; (void)countersBufferOffset;
}
- (void)resetTextureAccessCounters:(id<MTLTexture>)texture region:(MTLRegion)region mipLevel:(NSUInteger)mipLevel slice:(NSUInteger)slice {
    (void)texture; (void)region; (void)mipLevel; (void)slice;
}
- (void)updateFence:(id<MTLFence>)fence { (void)fence; }
- (void)waitForFence:(id<MTLFence>)fence { (void)fence; }
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }

- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    // Coalesce with subsequent render/blit passes in this command buffer; flushed at -commit.
    [super endEncoding];
}

@end
