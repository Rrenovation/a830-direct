/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Generated/frozen from schema/fence_contract.schema (ABI v1.0). */
#ifndef A830_PM4_FENCE_CONTRACT_H
#define A830_PM4_FENCE_CONTRACT_H

#include <stddef.h>
#include <stdint.h>

#include "a830_pm4/resource_contract.h"

#ifdef __cplusplus
extern "C" {
#endif

enum A830FenceOpKind {
    A830_FENCE_OP_INVALID        = 0,
    A830_FENCE_OP_WAIT           = 1,
    A830_FENCE_OP_SIGNAL         = 2,
    A830_FENCE_OP_MEMORY_BARRIER = 3,
    A830_FENCE_OP_EVENT_SIGNAL   = 4,
    A830_FENCE_OP_EVENT_WAIT     = 5,
};

enum A830StageMask {
    A830_CB_STAGE_TOP_OF_PIPE   = 1u << 0,
    A830_CB_STAGE_VERTEX        = 1u << 1,
    A830_CB_STAGE_FRAGMENT      = 1u << 2,
    A830_CB_STAGE_COMPUTE       = 1u << 3,
    A830_CB_STAGE_BLIT          = 1u << 4,
    A830_CB_STAGE_COLOR_OUTPUT  = 1u << 5,
    A830_CB_STAGE_DEPTH_STENCIL = 1u << 6,
    A830_CB_STAGE_HOST          = 1u << 7,
    A830_CB_STAGE_ALL_COMMANDS  = 0xFFu,
};

typedef struct A830FenceToken {
    uint32_t backend_kind;
    uint32_t ctx_id;
    uint64_t generation;
    uint64_t value;
} A830FenceToken;

typedef struct A830FenceDependency {
    A830FenceToken token;
    uint32_t op_kind;
    uint32_t stage_mask;
} A830FenceDependency;

typedef struct A830RetireRecord {
    A830FenceToken fence;
    A830ResourceToken resource_token;
} A830RetireRecord;

A830_CB_STATIC_ASSERT(sizeof(A830FenceToken) == 24, "NmFenceToken must be 24 bytes");
A830_CB_STATIC_ASSERT(offsetof(A830FenceToken, backend_kind) == 0, "NmFenceToken.backend_kind");
A830_CB_STATIC_ASSERT(offsetof(A830FenceToken, ctx_id) == 4, "NmFenceToken.ctx_id");
A830_CB_STATIC_ASSERT(offsetof(A830FenceToken, generation) == 8, "NmFenceToken.generation");
A830_CB_STATIC_ASSERT(offsetof(A830FenceToken, value) == 16, "NmFenceToken.value");

A830_CB_STATIC_ASSERT(sizeof(A830FenceDependency) == 32, "NmFenceDependency must be 32 bytes");
A830_CB_STATIC_ASSERT(offsetof(A830FenceDependency, token) == 0, "NmFenceDependency.token");
A830_CB_STATIC_ASSERT(offsetof(A830FenceDependency, op_kind) == 24, "NmFenceDependency.op_kind");
A830_CB_STATIC_ASSERT(offsetof(A830FenceDependency, stage_mask) == 28, "NmFenceDependency.stage_mask");

A830_CB_STATIC_ASSERT(sizeof(A830RetireRecord) == 40, "NmRetireRecord must be 40 bytes");
A830_CB_STATIC_ASSERT(offsetof(A830RetireRecord, fence) == 0, "NmRetireRecord.fence");
A830_CB_STATIC_ASSERT(offsetof(A830RetireRecord, resource_token) == 24, "NmRetireRecord.resource_token");

#ifdef __cplusplus
}
#endif

#endif /* A830_PM4_FENCE_CONTRACT_H */
