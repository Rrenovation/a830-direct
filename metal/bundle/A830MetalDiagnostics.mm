// SPDX-License-Identifier: MIT
// Unified sandbox-penetrating os_log diagnostics, lock-free FNV-1a dedup,
// runtime control flags, and A830IB01 / A830TX01 offline replay dumpers.
#include "A830MetalTypes.h"
#include <os/log.h>
#include <sys/sysctl.h>
#include "a830_func_constants.hpp"
#include <cstdarg>
#include <errno.h>
#include <fcntl.h>

A830_INTERNAL uint32_t        gA830DbgMask     = 0u;
A830_INTERNAL uint32_t        gA830EnvCtrlMask = 0u;
A830_INTERNAL A830TraceFilter gA830TraceFilter = { 0u, 0u, 0u, false };

static char gA830DumpDir[512]; // Zero-init BSS; populated once in a830InitDebugConfig().
static std::atomic<uint32_t> sDumpSeq{0u};
static std::atomic<int>      sDumpDenied{0};

static inline bool a830EnvFlagOn(const char *name) {
    const char *e = std::getenv(name);
    return e && e[0] != '\0' && e[0] != '0';
}

static os_log_t a830OsLog(void) {
    static os_log_t sLog = nil;
    static dispatch_once_t once = 0;
    dispatch_once(&once, ^{
        sLog = os_log_create("org.a830direct.metal", "driver");
    });
    return sLog;
}

static void a830LogEnvOverride(const char *msg) {
    // Emit directly via os_log + kern.annibale.say (cannot call a830LogDiag here:
    // we run inside a830InitDebugConfig()'s dispatch_once block).
    char clean[252]{};
    const size_t n = a830::sanitizeDiagText(msg, clean, sizeof(clean));
    if (n == 0u) return;
    os_log_error(a830OsLog(), "%{public}s", clean);
    const size_t sayLen = (n <= 232u) ? n : 232u;
    clean[sayLen] = '\0';
    (void)sysctlbyname("kern.annibale.say", nullptr, nullptr, clean, sayLen + 1u);
}

static void a830ApplyKernelEnvOverrides(void) {
    char buf[4096];
    size_t sz = sizeof(buf) - 1u;
    if (sysctlbyname("kern.annibale.env", buf, &sz, nullptr, 0) != 0 || sz == 0u || buf[0] == '\0') {
        return;
    }
    if (sz >= sizeof(buf)) sz = sizeof(buf) - 1u;
    buf[sz] = '\0';

    const char *prog = getprogname();
    char *p = buf;
    char *end = buf + sz;
    while (p < end && *p != '\0') {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
        if (p >= end || *p == '\0') break;
        char *tok = p;
        while (p < end && *p != '\0' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') ++p;
        if (p < end) *p++ = '\0';

        char *colon = std::strchr(tok, ':');
        if (!colon) continue;
        *colon = '\0';
        const char *proc = tok;
        char *spec = colon + 1;
        if (!((proc[0] == '*' && proc[1] == '\0') || (prog && std::strcmp(proc, prog) == 0))) {
            continue;
        }
        char line[252]{};
        if (spec[0] == '-') {
            const char *name = spec + 1;
            if (name[0] == '\0') continue;
            unsetenv(name);
            std::snprintf(line, sizeof(line), "[A830-ENV] kern.annibale.env: %s:%s (prog=%s)",
                          proc, spec, prog ? prog : "?");
            a830LogEnvOverride(line);
        } else if (char *eq = std::strchr(spec, '='); eq && eq != spec) {
            const char *val = eq + 1;
            *eq = '\0';
            setenv(spec, val, 1);
            std::snprintf(line, sizeof(line), "[A830-ENV] kern.annibale.env: %s:%s=%s (prog=%s)",
                          proc, spec, val, prog ? prog : "?");
            a830LogEnvOverride(line);
        }
    }
}

A830_INTERNAL void a830InitDebugConfig(void) {
    static dispatch_once_t once = 0;
    dispatch_once(&once, ^{
        a830ApplyKernelEnvOverrides();
        uint32_t mask = 0u;
        if (const char *env = std::getenv("A830_DEBUG"); env && *env) {
            if (*env == '0' || (*env >= '1' && *env <= '9')) {
                mask = static_cast<uint32_t>(std::strtoul(env, nullptr, 0)) & 0x3Fu;
            } else {
                if (std::strstr(env, "pass"))    mask |= A830_DBG_PASS;
                if (std::strstr(env, "layout"))  mask |= A830_DBG_LAYOUT;
                if (std::strstr(env, "blit"))    mask |= A830_DBG_BLIT;
                if (std::strstr(env, "compute")) mask |= A830_DBG_COMPUTE;
                if (std::strstr(env, "shader"))  mask |= A830_DBG_SHADER;
                if (std::strstr(env, "bo"))      mask |= A830_DBG_BO;
                if (std::strstr(env, "all"))     mask = 0x3Fu;
            }
        }
        uint32_t envCtrl = (mask << 16u);
        if (a830EnvFlagOn("A830_DEBUG_QC")) {
            envCtrl |= A830_CTRL_DEBUG_QC;
        }
        if (const char *rm = std::getenv("A830_RENDER_MODE"); rm && std::strcmp(rm, "sysmem") == 0) {
            envCtrl |= A830_CTRL_FORCE_SYSMEM;
        }
        if (a830EnvFlagOn("A830_DISABLE_UBWC5")) {
            envCtrl |= A830_CTRL_DISABLE_UBWC;
        }
        if (a830EnvFlagOn("A830_DISABLE_LRZ")) {
            envCtrl |= A830_CTRL_DISABLE_LRZ;
        }
        if (const char *d = std::getenv("A830_DUMP_DIR"); d && d[0] != '\0') {
            std::snprintf(gA830DumpDir, sizeof(gA830DumpDir), "%s", d);
            envCtrl |= A830_CTRL_EMIT_DUMP;
        }
        if (a830EnvFlagOn("A830_GPU_TIMESTAMPS") || a830EnvFlagOn("NM_GPU_TIMESTAMPS")) {
            envCtrl |= A830_CTRL_GPU_TIMESTAMPS;
        }
        if (a830EnvFlagOn("A830_DISABLE_HW_BINNING")) {
            envCtrl |= A830_CTRL_DISABLE_HW_BINNING;
        }
        if (mask == 0u) {
            uint32_t kmask = 0u;
            size_t klen = sizeof(kmask);
            if (sysctlbyname("kern.a830_dbg_mask", &kmask, &klen, nullptr, 0) == 0) {
                mask = (kmask >> 16) & 0x3Fu; // Bits 16..21 mirror A830_DBG_PASS..A830_DBG_BO
            }
        }
        A830TraceFilter tf = { 0u, 0u, 0u, false };
        if (const char *sidEnv = std::getenv("A830_TRACE_SID")) {
            tf.sid = static_cast<uint32_t>(std::strtoul(sidEnv, nullptr, 10));
        }
        if (const char *szEnv = std::getenv("A830_TRACE_SIZE")) {
            const unsigned long w = std::strtoul(szEnv, nullptr, 10);
            const char *sep = std::strchr(szEnv, 'x');
            if (!sep) sep = std::strchr(szEnv, 'X');
            tf.width  = static_cast<uint32_t>(w);
            tf.height = sep ? static_cast<uint32_t>(std::strtoul(sep + 1, nullptr, 10)) : 0u;
        }
        tf.active = (tf.sid != 0u || tf.width != 0u);
        gA830EnvCtrlMask = envCtrl;
        gA830DbgMask     = mask;
        gA830TraceFilter = tf; // Written once before hooks read the scalar globals.
    });
}

A830_INTERNAL void a830LogDiag(const char *fmt, ...) {
    a830InitDebugConfig();
    char raw[1024]{};
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(raw, sizeof(raw), fmt, ap);
    va_end(ap);

    char clean[1024]{};
    const size_t n = a830::sanitizeDiagText(raw, clean, sizeof(clean));
    std::fprintf(stderr, "%s\n", clean);

    // Sandbox-penetrating os_log channel (visible in App / .appex via log show), rate-limited.
    static std::atomic<uint32_t> sOsLogCount{0u};
    if (sOsLogCount.fetch_add(1u, std::memory_order_relaxed) < 512u && n > 0u) {
        os_log_error(a830OsLog(), "%{public}s", clean);
    }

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

static void a830EmitDedupedLine(const char *msg) {
    // Lock-free 256-slot FNV-1a 64 dedup table (zero-init BSS -> 0 __GLOBAL__sub_I).
    uint64_t h = 14695981039346656037ULL;
    for (const char *p = msg; *p; ++p) {
        h ^= static_cast<uint8_t>(*p);
        h *= 1099511628211ULL;
    }
    if (h == 0ULL) h = 1ULL;
    static std::atomic<uint64_t> sSeen[256]{};
    uint32_t slot = static_cast<uint32_t>(h) & 255u;
    for (uint32_t probe = 0u; probe < 256u; ++probe, slot = (slot + 1u) & 255u) {
        const uint64_t seen = sSeen[slot].load(std::memory_order_relaxed);
        if (seen == h) return;
        if (seen == 0ULL) {
            uint64_t expected = 0ULL;
            if (sSeen[slot].compare_exchange_strong(expected, h, std::memory_order_relaxed)) {
                a830LogDiag("%s", msg);
            }
            return;
        }
    }
}

A830_INTERNAL void a830LogDiagOnce(const char *fmt, ...) {
    char raw[1024]{};
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(raw, sizeof(raw), fmt, ap);
    va_end(ap);
    a830EmitDedupedLine(raw);
}

A830_INTERNAL void a830NoteErrorOnce(const char *domain, NSInteger code, const char *fmt, ...) {
    char body[896]{};
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    char full[1024]{};
    std::snprintf(full, sizeof(full), "[A830Err %s:%ld] %s", domain, static_cast<long>(code), body);
    a830EmitDedupedLine(full);
}

struct A830DumpWriteSeg {
    const void *data;
    size_t      bytes;
};

static const char *a830ResolveDumpDir(const A830StatPage *st) {
    a830InitDebugConfig();
    if (sDumpDenied.load(std::memory_order_relaxed) != 0) return nullptr;
    if ((a830RuntimeCtrlFlags(st) & A830_CTRL_EMIT_DUMP) == 0u) return nullptr;
    return (gA830DumpDir[0] != '\0') ? gA830DumpDir : "/private/var/tmp";
}

static void a830WriteDumpFile(const char *dir, const char *prefix, const char *ext,
                              const A830DumpWriteSeg *segs, uint32_t segCount) {
    const uint32_t seq = sDumpSeq.fetch_add(1u, std::memory_order_relaxed);
    if (seq >= 8u) return; // At most 8 dumps per process.
    char path[640];
    std::snprintf(path, sizeof(path), "%s/%s-%d-%u.%s", dir, prefix, static_cast<int>(getpid()), seq, ext);
    const int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        if (errno == EPERM || errno == EACCES || errno == EROFS) {
            sDumpDenied.store(1, std::memory_order_relaxed);
        }
        return;
    }
    for (uint32_t s = 0u; s < segCount; ++s) {
        const char *p = static_cast<const char *>(segs[s].data);
        size_t left = segs[s].bytes;
        while (left > 0u) {
            const ssize_t wr = write(fd, p, left);
            if (wr < 0 && errno == EINTR) continue;
            if (wr <= 0) {
                close(fd);
                unlink(path);
                return;
            }
            p += wr;
            left -= static_cast<size_t>(wr);
        }
    }
    close(fd);
}

A830_INTERNAL void a830DebugDumpIbFail(int status,
                                       uint32_t flags,
                                       uint32_t segCount,
                                       uint32_t passCount,
                                       uint32_t drawCount,
                                       uint32_t maxDwordsPerIb,
                                       uint64_t batchId,
                                       uint64_t firstIb1Iova,
                                       const uint32_t *ib1Words,
                                       uint32_t ib1Dwords,
                                       const uint32_t *ib2Words,
                                       uint32_t ib2Dwords,
                                       const A830StatPage *st) {
    const char *dir = a830ResolveDumpDir(st);
    if (!dir) return;
    A830EmitDumpIb01Header hdr{};
    std::memcpy(hdr.magic, A830_EMIT_DUMP_MAGIC_IB01, 8u);
    hdr.emitStatus     = static_cast<int32_t>(status);
    hdr.flags          = flags;
    hdr.ib1Dwords      = ib1Words ? ib1Dwords : 0u;
    hdr.ib2Dwords      = ib2Words ? ib2Dwords : 0u;
    hdr.segCount       = segCount;
    hdr.passCount      = passCount;
    hdr.drawCount      = drawCount;
    hdr.maxDwordsPerIb = maxDwordsPerIb;
    hdr.batchId        = batchId;
    hdr.firstIb1Iova   = firstIb1Iova;
    hdr.reserved       = 0ULL;
    const A830DumpWriteSeg segs[3] = {
        { &hdr, sizeof(hdr) },
        { ib1Words, static_cast<size_t>(hdr.ib1Dwords) * sizeof(uint32_t) },
        { ib2Words, static_cast<size_t>(hdr.ib2Dwords) * sizeof(uint32_t) },
    };
    a830WriteDumpFile(dir, "emit-fail", "nmib", segs, 3u);
}

A830_INTERNAL void a830DebugDumpPackTexFail(const A830TextureDescParams *params,
                                            uint32_t mtlFmt,
                                            uint32_t swizzle,
                                            int32_t status,
                                            uint32_t flags,
                                            const A830StatPage *st) {
    const char *dir = a830ResolveDumpDir(st);
    if (!dir) return;
    A830EmitDumpTx01 rec{};
    std::memcpy(rec.magic, A830_EMIT_DUMP_MAGIC_TX01, 8u);
    rec.params  = *params;
    rec.mtlFmt  = mtlFmt;
    rec.swizzle = swizzle;
    rec.status  = status;
    rec.flags   = flags;
    const A830DumpWriteSeg segs[1] = {
        { &rec, sizeof(rec) },
    };
    a830WriteDumpFile(dir, "tex-fail", "nmtx", segs, 1u);
}
