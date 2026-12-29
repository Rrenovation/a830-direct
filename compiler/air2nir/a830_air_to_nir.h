/* SPDX-License-Identifier: MIT */
/*
 * a830_air_to_nir.h -- C/C++ entry point lowering real Apple Metal AIR bitcode
 * (`BC\xC0\xDE` or `0x0B17C0DE` wrapped, as returned by iOS 26 `-[MTLFunction bitcodeData]`)
 * directly into real Mesa `nir_shader *` and compiling to Adreno 830v2 Gen8 ISA
 * via pure static `libfreedreno_ir3.a`.
 *
 * ZERO libLLVM, ZERO SPIR-V, ZERO Gallium, ZERO Vulkan!
 */
#ifndef A830_AIR_TO_NIR_H
#define A830_AIR_TO_NIR_H

#include "a830_ir3_mesa_bridge.h"

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

struct A830AirCompileResult {
    int32_t                  status;            /* A830_IR3_OK (0) on success */
    uint32_t                 buffer_slot_mask;  /* Bitmask of Metal [[buffer(N)]] slots used */
    uint32_t                 const_buf_mask;    /* Bitmask of read-only device/constant buffers */
    uint32_t                 max_buffer_slot;   /* Highest buffer slot + 1 */
    struct A830MesaIr3Program prog;             /* Compiled Adreno 830v2 Gen8 ISA + metadata */
};

/* Decode AIR LLVM bitcode (zero-libLLVM), lower `entry_name` (or first entry if NULL)
 * to real Mesa NIR, and compile to Adreno 830v2 Gen8 machine code via static ir3. */
int32_t a830_air_compile_to_ir3(A830MesaIr3Context *ir3_ctx,
                                const uint8_t *air_bitcode,
                                size_t air_bitcode_len,
                                const char *entry_name,
                                uint32_t local_size_x,
                                uint32_t local_size_y,
                                uint32_t local_size_z,
                                bool emit_disasm,
                                struct A830AirCompileResult *out);

void a830_air_free_result(struct A830AirCompileResult *res);

#ifdef __cplusplus
}
#endif

#endif /* A830_AIR_TO_NIR_H */
