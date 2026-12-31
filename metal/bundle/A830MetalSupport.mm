// SPDX-License-Identifier: MIT
// Diagnostic logging, BO helpers, and singleton profiling counters.
#include "A830MetalInternal.h"
#include "a830_func_constants.hpp"

A830_INTERNAL NSString *a830SafeNSString(const char *s, NSString *fallback) {
    NSString *fb = fallback ? fallback : @"";
    if (!s || s[0] == '\0') return fb;
    NSString *ns = [NSString stringWithUTF8String:s];
    if (ns) return ns;
    ns = [[NSString alloc] initWithBytes:s length:std::strlen(s) encoding:NSISOLatin1StringEncoding];
    return ns ? ns : fb;
}

A830_INTERNAL void a830LogDiag(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
A830_INTERNAL void a830LogDiag(const char *fmt, ...) {
    char raw[1024]{};
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(raw, sizeof(raw), fmt, ap);
    va_end(ap);

    char clean[1024]{};
    const size_t n = a830::sanitizeDiagText(raw, clean, sizeof(clean));
    std::fprintf(stderr, "%s\n", clean);

    // Mirror non-hot-path compiler/specialization diagnostics to kern.annibale.say
    // (chunked to <=232B so kernel's 255B say buffer never truncates compiler error details).
    static std::atomic<uint32_t> sSayCount{0u};
    const uint32_t seq = sSayCount.fetch_add(1u, std::memory_order_relaxed);
    if (seq < 512u && n > 0u) {
        constexpr size_t kChunk = 232u;
        if (n <= kChunk) {
            (void)sysctlbyname("kern.annibale.say", nullptr, nullptr, clean, n + 1u);
        } else {
            for (size_t off = 0u, part = 0u; off < n && part < 4u; off += kChunk, ++part) {
                char seg[252]{};
                const size_t take = (n - off > kChunk) ? kChunk : (n - off);
                int len = 0;
                if (part == 0u) {
                    len = std::snprintf(seg, sizeof(seg), "%.*s", static_cast<int>(take), clean + off);
                } else {
                    len = std::snprintf(seg, sizeof(seg), "  +%zu: %.*s", part, static_cast<int>(take), clean + off);
                }
                if (len > 0) {
                    (void)sysctlbyname("kern.annibale.say", nullptr, nullptr, seg, static_cast<size_t>(len) + 1u);
                }
            }
        }
    }
}

A830_INTERNAL bool a830AllocBo(io_connect_t conn, uint32_t ctxHandle, uint64_t sizeBytes, uint32_t flags, A830BoAllocation &out) {
    out = A830BoAllocation{};
    auto &io = a830::iokit::api();
    if (!io.loaded() || !conn || ctxHandle == 0u || sizeBytes == 0ULL) return false;
    const uint64_t alignedSize = (sizeBytes + 4095ULL) & ~4095ULL;
    A830BoAllocReq req{};
    req.ctx_handle = ctxHandle;
    req.flags      = flags;
    req.bytes      = alignedSize;
    req.alignment  = 4096ULL;

    A830BoAllocReply resp{};
    size_t rsz = sizeof(resp);
    kern_return_t kr = io.callStruct(conn, A830_METHOD_BO_ALLOC,
                                     &req, sizeof(req), &resp, &rsz);
    if (kr != KERN_SUCCESS || resp.bo_handle == 0ULL || resp.gpu_iova == 0ULL) {
        return false;
    }

    out.handle      = resp.bo_handle;
    out.iova        = resp.gpu_iova;
    out.sizeBytes   = resp.actual_bytes ? resp.actual_bytes : alignedSize;
    out.cpuMapToken = resp.cpu_map_token;
    out.allocFlags  = flags;

    if ((flags & A830_BO_CPU_MAP) != 0u && out.cpuMapToken != 0u) {
        mach_vm_address_t va = 0;
        mach_vm_size_t    sz = 0;
        kr = io.mapMem64(conn, out.cpuMapToken,
                         mach_task_self(), &va, &sz, 1 /*kIOMapAnywhere*/);
        if (kr != KERN_SUCCESS || va == 0) {
            A830BoFreeReq freq{};
            freq.ctx_handle = ctxHandle;
            freq.bo_handle  = out.handle;
            io.callStruct(conn, A830_METHOD_BO_FREE, &freq, sizeof(freq), nullptr, nullptr);
            out = A830BoAllocation{};
            return false;
        }
        out.cpuPtr = reinterpret_cast<void *>(va);
    }
    return true;
}

A830_INTERNAL bool a830ImportIOSurfaceBo(io_connect_t conn,
                           uint32_t ctxHandle,
                           IOSurfaceRef surf,
                           uint32_t flags,
                           A830BoAllocation &out,
                           A830ImportedSurfaceLayout *outLayout) {
    out = A830BoAllocation{};
    if (outLayout) *outLayout = A830ImportedSurfaceLayout{};
    auto &io = a830::iokit::api();
    if (!io.loaded() || !conn || ctxHandle == 0u || !surf) return false;
    A830ImportIOSurfaceReq req{};
    req.ctx_handle   = ctxHandle;
    req.iosurface_id = IOSurfaceGetID(surf);
    req.flags        = flags;

    A830ImportIOSurfaceReply resp{};
    size_t rsz = sizeof(resp);
    kern_return_t kr = io.callStruct(conn, A830_METHOD_IMPORT_IOSURFACE,
                                     &req, sizeof(req), &resp, &rsz);
    if (kr != KERN_SUCCESS || resp.bo_handle == 0ULL || resp.gpu_iova == 0ULL) {
        return false;
    }
    out.handle    = resp.bo_handle;
    out.iova      = resp.gpu_iova;
    out.sizeBytes = resp.bytes;
    if (outLayout) {
        outLayout->modifier    = resp.layout_modifier;
        outLayout->pixelOffset = resp.ubwc_pixel_offset;
        outLayout->pixelStride = resp.ubwc_pixel_stride;
        outLayout->metaStride  = resp.ubwc_meta_stride;
    }
    return true;
}

A830_INTERNAL bool a830ImportUserptrBo(io_connect_t conn,
                         uint32_t ctxHandle,
                         void *userPtr,
                         uint64_t length,
                         uint32_t flags,
                         A830BoAllocation &out) {
    out = A830BoAllocation{};
    auto &io = a830::iokit::api();
    if (!io.loaded() || !conn || ctxHandle == 0u || !userPtr || length == 0ULL) return false;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(userPtr);
    const uint64_t pageBase = static_cast<uint64_t>(addr) & ~4095ULL;
    const uint64_t viewOff  = static_cast<uint64_t>(addr) - pageBase;
    if (length > UINT64_MAX - viewOff - 4095ULL) return false;
    const uint64_t wireBytes = (viewOff + length + 4095ULL) & ~4095ULL;

    A830ImportUserptrReq req{};
    req.ctx_handle = ctxHandle;
    req.flags      = flags;
    req.user_va    = pageBase;
    req.bytes      = wireBytes;

    A830ImportUserptrReply resp{};
    size_t rsz = sizeof(resp);
    kern_return_t kr = io.callStruct(conn, A830_METHOD_IMPORT_USERPTR,
                                     &req, sizeof(req), &resp, &rsz);
    if (kr != KERN_SUCCESS || resp.bo_handle == 0ULL || resp.gpu_iova == 0ULL) {
        return false;
    }
    out.handle      = resp.bo_handle;
    out.iova        = resp.gpu_iova + viewOff;
    out.sizeBytes   = length;
    out.cpuMapToken = 0u; // Caller-owned mapping; never unmap via IOConnectUnmapMemory64
    out.cpuPtr      = userPtr;
    return true;
}

A830_INTERNAL void a830FreeBo(io_connect_t conn, uint32_t ctxHandle, A830BoAllocation &bo) {
    auto &io = a830::iokit::api();
    if (!io.loaded() || !conn || bo.handle == 0ULL) return;
    if (bo.cpuPtr && bo.cpuMapToken != 0u) {
        io.unmapMem64(conn, bo.cpuMapToken,
                      mach_task_self(), reinterpret_cast<mach_vm_address_t>(bo.cpuPtr));
        bo.cpuPtr = nullptr;
    }
    A830BoFreeReq req{};
    req.ctx_handle = ctxHandle;
    req.bo_handle  = bo.handle;
    req.last_fence = 0ULL;
    io.callStruct(conn, A830_METHOD_BO_FREE, &req, sizeof(req), nullptr, nullptr);
    bo = A830BoAllocation{};
}

A830_INTERNAL A830ProfCounters gA830Prof{};

A830_INTERNAL bool a830ProfEnabled() {
    static const bool sOn = []() {
        const char *e = std::getenv("A830_PROFILE");
        if (e && e[0] != '\0' && e[0] != '0') return true;
        return ::access("/private/var/tmp/a830_profile.on", F_OK) == 0;
    }();
    return sOn;
}

A830_INTERNAL void a830ProfDumpAndReset(const char *tag) {
    if (!a830ProfEnabled()) return;
    const uint64_t p = gA830Prof.passes.exchange(0, std::memory_order_relaxed);
    const uint64_t d = gA830Prof.draws.exchange(0, std::memory_order_relaxed);
    const uint64_t bb = gA830Prof.batchBuildNs.exchange(0, std::memory_order_relaxed);
    const uint64_t pe = gA830Prof.pm4EmitNs.exchange(0, std::memory_order_relaxed);
    const uint64_t ic = gA830Prof.ibCopyNs.exchange(0, std::memory_order_relaxed);
    const uint64_t bl = gA830Prof.bindlessNs.exchange(0, std::memory_order_relaxed);
    const uint64_t cm = gA830Prof.commitNs.exchange(0, std::memory_order_relaxed);
    const uint64_t wf = gA830Prof.waitFenceNs.exchange(0, std::memory_order_relaxed);
    const uint64_t wfc = gA830Prof.waitFenceCalls.exchange(0, std::memory_order_relaxed);
    const uint64_t dw1 = gA830Prof.ib1Dwords.exchange(0, std::memory_order_relaxed);
    const uint64_t dw2 = gA830Prof.ib2Dwords.exchange(0, std::memory_order_relaxed);
    const uint64_t sg = gA830Prof.segs.exchange(0, std::memory_order_relaxed);
    const uint64_t uh = gA830Prof.stagedUboHits.exchange(0, std::memory_order_relaxed);
    const uint64_t um = gA830Prof.stagedUboMisses.exchange(0, std::memory_order_relaxed);
    (void)sg; (void)uh; (void)um;
    const uint64_t cbs = gA830Prof.commits.exchange(0, std::memory_order_relaxed);
    const uint64_t dwc = gA830Prof.directWaitCompCalls.exchange(0, std::memory_order_relaxed);
    const uint64_t dwcn = gA830Prof.directWaitCompNs.exchange(0, std::memory_order_relaxed);
    const uint64_t dws = gA830Prof.directWaitSchedCalls.exchange(0, std::memory_order_relaxed);
    const uint64_t dwsn = gA830Prof.directWaitSchedNs.exchange(0, std::memory_order_relaxed);
    const uint64_t swc = gA830Prof.sliceWaitCalls.exchange(0, std::memory_order_relaxed);
    const uint64_t swn = gA830Prof.sliceWaitNs.exchange(0, std::memory_order_relaxed);
    const uint64_t t63 = gA830Prof.tiled63Allocs.exchange(0, std::memory_order_relaxed);
    const uint64_t lrt = gA830Prof.linearPrivateRtAllocs.exchange(0, std::memory_order_relaxed);
    const uint64_t hsc = gA830Prof.hasSchedCb.exchange(0, std::memory_order_relaxed);
    const uint64_t hcc = gA830Prof.hasCompCb.exchange(0, std::memory_order_relaxed);
    const uint64_t bph = gA830Prof.boPoolHits.exchange(0, std::memory_order_relaxed);
    const uint64_t bac = gA830Prof.boAllocCalls.exchange(0, std::memory_order_relaxed);
    const uint64_t ban = gA830Prof.boAllocNs.exchange(0, std::memory_order_relaxed);
    const uint64_t ibs = gA830Prof.ibsSubmitted.exchange(0, std::memory_order_relaxed);
    const uint64_t pwc = gA830Prof.pendWaitCalls.exchange(0, std::memory_order_relaxed);
    const uint64_t pwn = gA830Prof.pendWaitNs.exchange(0, std::memory_order_relaxed);
    const uint64_t retc = gA830Prof.retainCalls.exchange(0, std::memory_order_relaxed);
    const uint64_t retn = gA830Prof.retainNs.exchange(0, std::memory_order_relaxed);
    const uint64_t reapn = gA830Prof.reapNs.exchange(0, std::memory_order_relaxed);
    const uint64_t rpc = gA830Prof.rpCount.exchange(0, std::memory_order_relaxed);
    const uint64_t rpi = gA830Prof.rpInitNs.exchange(0, std::memory_order_relaxed);
    const uint64_t rpe = gA830Prof.rpEndNs.exchange(0, std::memory_order_relaxed);
    const uint64_t sbc = gA830Prof.setBytesCalls.exchange(0, std::memory_order_relaxed);
    const uint64_t sbn = gA830Prof.setBytesNs.exchange(0, std::memory_order_relaxed);
    const uint64_t slk = gA830Prof.scratchLockCalls.exchange(0, std::memory_order_relaxed);
    const uint64_t dpn = gA830Prof.drawPrepNs.exchange(0, std::memory_order_relaxed);
    NmPm4FlexStats fl{};
    nm_pm4_a830_get_flex_stats(&fl);
    const double div = cbs ? static_cast<double>(cbs) : 1.0;
    const char *prog = getprogname() ? getprogname() : "?";
    char profBuf1[240], profBuf2[240];
    std::snprintf(profBuf1, sizeof(profBuf1),
            "[A830Prof1 %s %s] cbs=%llu rp=%.1f draws=%.1f ib1=%.0f ib2=%.0f | "
            "rpI=%.0f rpE=%.0f dPrep=%.0f bl=%.0f setB=%.0f(%.0f) ret=%.0f(%.0f)",
            tag, prog, (unsigned long long)cbs, rpc / div, d / div, dw1 / div, dw2 / div,
            (rpi / 1000.0) / div, (rpe / 1000.0) / div, (dpn / 1000.0) / div, (bl / 1000.0) / div,
            (sbn / 1000.0) / div, sbc / div,
            (retn / 1000.0) / div, retc / div);
    std::snprintf(profBuf2, sizeof(profBuf2),
            "[A830Prof2 %s %s] reap=%.0f pm4=%.0f copy=%.0f cm=%.0f scLk=%.1f "
            "bo=%.0f(h=%llu,a=%llu) sw=%.0f(%llu) flex(g=%llu,s=%llu)",
            tag, prog,
            (reapn / 1000.0) / div, (pe / 1000.0) / div, (ic / 1000.0) / div, (cm / 1000.0) / div,
            slk / div, (ban / 1000.0) / div, (unsigned long long)bph, (unsigned long long)bac,
            (swn / 1000.0) / div, (unsigned long long)swc,
            (unsigned long long)fl.gmem, (unsigned long long)fl.sysmem);
    (void)p; (void)bb; (void)ibs; (void)wf; (void)wfc; (void)dwc; (void)dwcn;
    (void)dws; (void)dwsn; (void)t63; (void)lrt; (void)hsc; (void)hcc; (void)pwc; (void)pwn;
    os_log_error(OS_LOG_DEFAULT, "%{public}s | %{public}s", profBuf1, profBuf2);
    fprintf(stderr, "%s\n%s\n", profBuf1, profBuf2);
    // Mirror explicitly enabled A830Prof summary lines to kern.annibale.say (only 2 lines per 64 CBs).
    char sayLine[240]{};
    size_t n = a830::sanitizeDiagText(profBuf1, sayLine, sizeof(sayLine));
    if (n > 0u) (void)sysctlbyname("kern.annibale.say", nullptr, nullptr, sayLine, n);
    n = a830::sanitizeDiagText(profBuf2, sayLine, sizeof(sayLine));
    if (n > 0u) (void)sysctlbyname("kern.annibale.say", nullptr, nullptr, sayLine, n);
}
