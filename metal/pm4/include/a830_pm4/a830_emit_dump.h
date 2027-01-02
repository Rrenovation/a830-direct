/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Shared offline emit-dump wire formats for A830MetalDiagnostics and tools/a830-emit-replay.
 * Pure C11/C++20 POD headers with explicit alignment and zero implicit padding.
 */
#ifndef A830_EMIT_DUMP_H
#define A830_EMIT_DUMP_H

#include <stdint.h>

#include "a830_pm4/descriptors_a830.h"

#ifdef __cplusplus
extern "C" {
#define A830_DUMP_STATIC_ASSERT(cond, msg) static_assert((cond), msg)
#else
#define A830_DUMP_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#endif

#define A830_EMIT_DUMP_MAGIC_CB01 "A830CB01"
#define A830_EMIT_DUMP_MAGIC_CB02 "A830CB02"
#define A830_EMIT_DUMP_MAGIC_TX01 "A830TX01"
#define A830_EMIT_DUMP_MAGIC_IB01 "A830IB01"

/* Legacy CB dump header (matches existing A830MetalSupport.mm writer):
 * followed by A830Pm4EmitConfig + cmdCount * A830CommandRecord + payloadBytes. */
typedef struct A830EmitDumpCb01Header {
    char     magic[8];
    int32_t  status;
    uint32_t cmdCount;
    uint32_t payloadBytes;
} A830EmitDumpCb01Header;
A830_DUMP_STATIC_ASSERT(sizeof(A830EmitDumpCb01Header) == 20, "CB01 header must be 20 bytes");

/* Self-describing CB dump header:
 * followed immediately by recordsBytes (A830CommandRecord[]) + payloadBytes. */
typedef struct A830EmitDumpCb02Header {
    char     magic[8];
    int32_t  emitStatus;
    uint32_t maxDw;
    uint32_t maxBo;
    uint32_t maxReloc;
    uint32_t maxSeg;
    uint32_t batchFlags;
    uint32_t recordCount;
    uint32_t payloadBytes;
    uint32_t recordsBytes;
    uint32_t reserved;
    uint64_t batchId;
} A830EmitDumpCb02Header;
A830_DUMP_STATIC_ASSERT(sizeof(A830EmitDumpCb02Header) == 56, "CB02 header must be 56 bytes");

/* Fixed-size texture descriptor dump record (swizzle = r | (g<<8) | (b<<16) | (a<<24)). */
typedef struct A830EmitDumpTx01 {
    char                    magic[8];
    A830TextureDescParams params;
    uint32_t                mtlFmt;
    uint32_t                swizzle;
    int32_t                 status;
    uint32_t                flags;
} A830EmitDumpTx01;
A830_DUMP_STATIC_ASSERT(sizeof(A830EmitDumpTx01) == 88, "TX01 dump must be 88 bytes");

/* Fixed-size 64B direct IB1/IB2 emit dump header (followed by ib1Bytes + ib2Bytes). */
typedef struct A830EmitDumpIb01Header {
    char     magic[8];
    int32_t  emitStatus;
    uint32_t flags;
    uint32_t ib1Dwords;
    uint32_t ib2Dwords;
    uint32_t segCount;
    uint32_t passCount;
    uint32_t drawCount;
    uint32_t maxDwordsPerIb;
    uint64_t batchId;
    uint64_t firstIb1Iova;
    uint64_t reserved;
} A830EmitDumpIb01Header;
A830_DUMP_STATIC_ASSERT(sizeof(A830EmitDumpIb01Header) == 64, "IB01 header must be 64 bytes");

#undef A830_DUMP_STATIC_ASSERT

#ifdef __cplusplus
}
#endif

#endif /* A830_EMIT_DUMP_H */
