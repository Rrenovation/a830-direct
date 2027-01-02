// SPDX-License-Identifier: MIT
// Unified sandbox-penetrating diagnostics, lock-free dedup, runtime control flags, and offline dumps.
#pragma once

#include <atomic>
#include <cstdint>

#include "a830_ring_abi.h"
#include "a830_pm4/descriptors_a830.h"
#include "a830_pm4/a830_emit_dump.h"

#ifndef A830_CTRL_DISABLE_HW_BINNING
#define A830_CTRL_DISABLE_HW_BINNING (1u << 28)
#endif

#ifndef A830_INTERNAL
#define A830_INTERNAL __attribute__((visibility("hidden")))
#endif

// Legacy pass/stage log bits (mirrored into A830RuntimeCtrlFlags bits 16..21).
enum A830DbgBit : uint32_t {
    A830_DBG_PASS    = 1u << 0,
    A830_DBG_LAYOUT  = 1u << 1,
    A830_DBG_BLIT    = 1u << 2,
    A830_DBG_COMPUTE = 1u << 3,
    A830_DBG_SHADER  = 1u << 4,
    A830_DBG_BO      = 1u << 5,
};

struct A830TraceFilter {
    uint32_t sid;
    uint32_t width;
    uint32_t height;
    bool     active;
};

// Plain zero-initialized BSS scalars (populated once by a830InitDebugConfig(), 0 __GLOBAL__sub_I).
extern A830_INTERNAL uint32_t        gA830DbgMask;
extern A830_INTERNAL uint32_t        gA830EnvCtrlMask;
extern A830_INTERNAL A830TraceFilter gA830TraceFilter;

A830_INTERNAL void a830InitDebugConfig(void);
A830_INTERNAL void a830LogDiag(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
A830_INTERNAL void a830LogDiagOnce(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
A830_INTERNAL void a830NoteErrorOnce(const char *domain, NSInteger code, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

// Upgraded self-describing offline replay dumps (A830IB01 & A830TX01).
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
                                       const A830StatPage *st);

A830_INTERNAL void a830DebugDumpPackTexFail(const A830TextureDescParams *params,
                                            uint32_t mtlFmt,
                                            uint32_t swizzle,
                                            int32_t status,
                                            uint32_t flags,
                                            const A830StatPage *st);

// Zero-restart unified runtime control bitmap (1 L1 relaxed load on active path, 0 syscalls).
inline uint32_t a830RuntimeCtrlFlags(const A830StatPage *st) {
    return gA830EnvCtrlMask | (st ? __atomic_load_n(&st->runtime_ctrl_flags, __ATOMIC_RELAXED) : 0u);
}

inline bool a830DebugQcEnabled(void) {
    return (gA830EnvCtrlMask & A830_CTRL_DEBUG_QC) != 0u;
}

inline bool a830DebugQcEnabledForStat(const A830StatPage *st) {
    return (a830RuntimeCtrlFlags(st) & A830_CTRL_DEBUG_QC) != 0u;
}

inline bool a830DbgMatchFilter(uint32_t w, uint32_t h, uint32_t sid) {
    if (!gA830TraceFilter.active) return true;
    const bool sidMatch = (gA830TraceFilter.sid != 0u && gA830TraceFilter.sid == sid);
    const bool sizeMatch = (gA830TraceFilter.width != 0u && gA830TraceFilter.width == w &&
                            gA830TraceFilter.height == h);
    return sidMatch || sizeMatch;
}

// One-shot per-callsite unsupported Metal entry log (zero locks, relaxed atomic exchange).
#define A830_NOTE_UNSUPPORTED(detail)                                              \
    do {                                                                           \
        static std::atomic<bool> a830UnsupLogged_{false};                          \
        if (!a830UnsupLogged_.exchange(true, std::memory_order_relaxed)) {         \
            a830LogDiag("[A830Unsupported] %s", (detail));                         \
        }                                                                          \
    } while (0)
