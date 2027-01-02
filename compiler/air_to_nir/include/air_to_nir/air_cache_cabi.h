/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Atomic on-disk binary pipeline cache for Zero-m2v Apple AIR -> A740 IR3 compiler.
 * Safe for C11, C++20, ObjC++, and Rust FFI. POSIX atomic write-temp + fsync + rename. */
#ifndef A830_AIR_CACHE_CABI_H
#define A830_AIR_CACHE_CABI_H

#include "air_to_nir/air_to_nir_cabi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define A830_AIR_CACHE_FORMAT_VERSION UINT32_C(12) /* v12: Gen8 VS/FS early_preamble + SP_PS_INITIAL_TEX prefetch + native half pow/powr + FS RO unroll */
#define A830_AIR_CACHE_KEY_BYTES      UINT32_C(32)
#define A830_AIR_CACHE_KEY_HEX_LEN    UINT32_C(65) /* 64 lowercase hex chars + NUL */

typedef enum A830AirCacheStatus {
    A830_AIR_CACHE_HIT          = 0,
    A830_AIR_CACHE_MISS         = 1,
    A830_AIR_CACHE_STORED       = 2,
    A830_AIR_CACHE_ERR_INVALID  = -1,
    A830_AIR_CACHE_ERR_IO       = -2,
    A830_AIR_CACHE_ERR_CORRUPT  = -3,
    A830_AIR_CACHE_ERR_MISMATCH = -4,
    A830_AIR_CACHE_ERR_OOM      = -5,
} A830AirCacheStatus;

typedef struct A830AirCacheKey {
    uint8_t bytes[A830_AIR_CACHE_KEY_BYTES];
    char    hex[A830_AIR_CACHE_KEY_HEX_LEN];
} A830AirCacheKey;

/* Compute deterministic 256-bit cache key for a compile request (chip_id, compiler revision,
 * C ABI version, semantic compile flags, local_size_override, function name, target AIR payload
 * hash, sorted function constants, sorted linked functions, and sorted visible function tables). */
A830AirStatus a830_air_cache_compute_key(uint32_t chip_id,
                                     const A830AirCompileRequest *req,
                                     A830AirCacheKey *out_key);

/* Load and SHA-256-validate a cached IR3 shader + full A740 hardware reflection.
 * On A830_AIR_CACHE_HIT, caller owns out_shader and frees it with a830_air_shader_free(). */
A830AirCacheStatus a830_air_cache_load(const char *cache_dir,
                                   uint32_t chip_id,
                                   const A830AirCacheKey *key,
                                   A830AirCompiledShader *out_shader);

/* Load and SHA-256-validate a cached IR3 shader from a single read-only packed NMAIRPK1 file
 * (process-wide PROT_READ mmap + O(log N) binary search). */
A830AirCacheStatus a830_air_cache_load_pack(const char *pack_path,
                                        uint32_t chip_id,
                                        const A830AirCacheKey *key,
                                        A830AirCompiledShader *out_shader);

/* Load from NMAIRPK1 pack with explicit mmap control: allow_mmap != 0 permits shared PROT_READ
 * mmap (for immutable read-only bundle resources); allow_mmap == 0 always reads into a bounded
 * private buffer so writable/user-controlled override files cannot raise SIGBUS on truncation. */
A830AirCacheStatus a830_air_cache_load_pack_ex(const char *pack_path,
                                           uint32_t chip_id,
                                           const A830AirCacheKey *key,
                                           int allow_mmap,
                                           A830AirCompiledShader *out_shader);

/* Atomically persist a compiled IR3 shader + reflection to `<cache_dir>/<h01>/<h23>/<hex>.nmir3`
 * via unique temp file + fsync + POSIX atomic rename (never leaves partial/torn cache files). */
A830AirCacheStatus a830_air_cache_store(const char *cache_dir,
                                    const A830AirCacheKey *key,
                                    const A830AirCompiledShader *shader);

/* Serialize a compiled IR3 shader + reflection into a self-authenticating .nmir3 blob.
 * On A830_AIR_CACHE_STORED, caller owns *out_bytes and frees it with free(). */
A830AirCacheStatus a830_air_cache_encode_blob(const A830AirCacheKey *key,
                                          const A830AirCompiledShader *shader,
                                          uint8_t **out_bytes,
                                          size_t *out_size);

/* Validate and decode a self-authenticating .nmir3 blob in memory (for flat-pack stores).
 * On A830_AIR_CACHE_HIT, caller owns out_shader and frees it with a830_air_shader_free(). */
A830AirCacheStatus a830_air_cache_decode_blob(const uint8_t *blob,
                                          size_t blob_size,
                                          uint32_t chip_id,
                                          const A830AirCacheKey *key,
                                          A830AirCompiledShader *out_shader);

/* Convenience helper: check cache_dir first (unless A830_AIR_FLAG_CAPTURE_DISASM or
 * A830_AIR_FLAG_CAPTURE_NIR is set), compile via a830_air_compile() on miss, and atomically store
 * on A830_AIR_OK. Never caches Contract 7 errors. */
A830AirStatus a830_air_compile_cached(A830AirCompiler *compiler,
                                  const char *cache_dir,
                                  const A830AirCompileRequest *req,
                                  A830AirCompiledShader *out_shader,
                                  int *out_cache_hit);

#ifdef __cplusplus
}
#endif

#endif /* A830_AIR_CACHE_CABI_H */
