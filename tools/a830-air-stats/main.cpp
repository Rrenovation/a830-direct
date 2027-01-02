// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline Adreno 830 Gen8 AIR -> ir3 static shader statistics tool.
// Usage: a830-air-stats-host [--no-fp16] <file1.metallib> [file2.metallib ...]

#include "air_to_nir/air_to_nir_cabi.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

bool read_file(const char *path, std::vector<uint8_t> &out) {
    out.clear();
    FILE *f = std::fopen(path, "rb");
    if (!f) return false;
    uint8_t buf[65536];
    size_t n = 0u;
    while ((n = std::fread(buf, 1u, sizeof(buf), f)) > 0u) {
        out.insert(out.end(), buf, buf + n);
    }
    const bool ok = !std::ferror(f);
    std::fclose(f);
    return ok;
}

const char *stage_tag(uint32_t st) {
    switch (st) {
        case A830_AIR_STAGE_VERTEX:   return "VS";
        case A830_AIR_STAGE_FRAGMENT: return "FS";
        case A830_AIR_STAGE_COMPUTE:  return "CS";
        case A830_AIR_STAGE_VISIBLE:  return "VIS";
        case A830_AIR_STAGE_EXTERN:   return "EXT";
        default:                      return "UNK";
    }
}

struct Stats {
    uint64_t count = 0u;
    uint64_t total_isa_bytes = 0u;
    uint64_t total_full_regs = 0u;
    uint64_t total_half_regs = 0u;
    uint64_t early_preamble_count = 0u;
    uint64_t prefetch_count = 0u;
    uint64_t prefetch_ops = 0u;
    uint64_t spill_count = 0u;
    uint64_t failed_count = 0u;

    void add(const Stats &o) {
        count += o.count;
        total_isa_bytes += o.total_isa_bytes;
        total_full_regs += o.total_full_regs;
        total_half_regs += o.total_half_regs;
        early_preamble_count += o.early_preamble_count;
        prefetch_count += o.prefetch_count;
        prefetch_ops += o.prefetch_ops;
        spill_count += o.spill_count;
        failed_count += o.failed_count;
    }

    void print(const char *label) const {
        std::printf(
            "SUMMARY %-40s count=%llu total_isa_bytes=%llu total_full_regs=%llu total_half_regs=%llu "
            "early_preamble_count=%llu prefetch_count=%llu prefetch_ops=%llu spill_count=%llu failed_count=%llu\n",
            label,
            static_cast<unsigned long long>(count),
            static_cast<unsigned long long>(total_isa_bytes),
            static_cast<unsigned long long>(total_full_regs),
            static_cast<unsigned long long>(total_half_regs),
            static_cast<unsigned long long>(early_preamble_count),
            static_cast<unsigned long long>(prefetch_count),
            static_cast<unsigned long long>(prefetch_ops),
            static_cast<unsigned long long>(spill_count),
            static_cast<unsigned long long>(failed_count));
    }
};

} // namespace

int main(int argc, char **argv) {
    uint32_t base_flags = A830_AIR_FLAG_ALLOW_FP16 | A830_AIR_FLAG_BINDLESS | A830_AIR_FLAG_FS_DESC_SET_1;
    std::vector<const char *> inputs;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--no-fp16") == 0) {
            base_flags &= ~A830_AIR_FLAG_ALLOW_FP16;
        } else {
            inputs.push_back(argv[i]);
        }
    }
    if (inputs.empty()) {
        std::fprintf(stderr, "Usage: %s [--no-fp16] <file1.metallib> [file2.metallib ...]\n", argv[0]);
        return 2;
    }

    A830AirCompiler *compiler = nullptr;
    if (a830_air_compiler_create(A830_AIR_CHIP_ADRENO_830, &compiler) != A830_AIR_OK) {
        std::fprintf(stderr, "ERROR: a830_air_compiler_create failed\n");
        return 1;
    }
    std::printf("REV %s\n", a830_air_compiler_revision());

    Stats grand;
    int rc = 0;
    for (const char *path : inputs) {
        std::vector<uint8_t> bytes;
        if (!read_file(path, bytes) || bytes.empty()) {
            std::fprintf(stderr, "ERROR: failed to read %s\n", path);
            rc = 1;
            continue;
        }
        A830AirFunctionDesc *funcs = nullptr;
        uint32_t func_count = 0u;
        const A830AirStatus lst = a830_air_metallib_list_functions(
            bytes.data(), bytes.size(), 0, &funcs, &func_count);
        if (lst != A830_AIR_OK) {
            std::fprintf(stderr, "ERROR: list_functions failed for %s (st=%d)\n",
                         path, static_cast<int>(lst));
            rc = 1;
            continue;
        }

        Stats st;
        std::printf("FILE %s functions=%u\n", path, func_count);
        for (uint32_t i = 0u; i < func_count; ++i) {
            const A830AirFunctionDesc &fd = funcs[i];
            if (fd.stage != A830_AIR_STAGE_VERTEX &&
                fd.stage != A830_AIR_STAGE_FRAGMENT &&
                fd.stage != A830_AIR_STAGE_COMPUTE) {
                continue;
            }
            ++st.count;
            A830AirCompileRequest req{};
            req.metallib_bytes = bytes.data();
            req.metallib_size  = bytes.size();
            req.function_name  = fd.name;
            req.flags          = base_flags;
            A830AirCompiledShader out{};
            const A830AirStatus cst = a830_air_compile(compiler, &req, &out);
            if (cst != A830_AIR_OK) {
                ++st.failed_count;
                std::printf("  %-3s %-48s FAIL st=%d %s\n",
                            stage_tag(fd.stage), fd.name ? fd.name : "<anon>",
                            static_cast<int>(cst),
                            out.error_detail_utf8 ? out.error_detail_utf8 : "");
                a830_air_shader_free(&out);
                continue;
            }
            const A830AirReflection &r = out.reflection;
            const bool ep = (r.flags & A830_AIR_REFL_EARLY_PREAMBLE) != 0u;
            const bool pf = r.num_sampler_prefetch > 0u;
            const bool sp = r.pvtmem_size_bytes > 0u;
            st.total_isa_bytes += r.binary_bytes;
            st.total_full_regs += r.full_reg_footprint;
            st.total_half_regs += r.half_reg_footprint;
            if (ep) ++st.early_preamble_count;
            if (pf) {
                ++st.prefetch_count;
                st.prefetch_ops += r.num_sampler_prefetch;
            }
            if (sp) ++st.spill_count;
            std::printf("  %-3s %-48s isa=%u full=%u half=%u ep=%u pf=%u spill=%u\n",
                        stage_tag(fd.stage), fd.name ? fd.name : "<anon>",
                        r.binary_bytes, r.full_reg_footprint, r.half_reg_footprint,
                        ep ? 1u : 0u, r.num_sampler_prefetch, r.pvtmem_size_bytes);
            a830_air_shader_free(&out);
        }
        a830_air_metallib_free_functions(funcs);
        st.print(path);
        grand.add(st);
    }
    grand.print("TOTAL");
    a830_air_compiler_destroy(compiler);
    return rc;
}
