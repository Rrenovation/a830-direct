// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ported from snwct/NativeMetal_SM8750 tools/nm-emit-replay/replay_emit_dump.cpp.
// Replay offline A830IB01 command-batch emit dumps and A830TX01 texture-descriptor
// dumps against liba830_pm4_static.a on host Linux.
//
//   build: scripts/build-metal-linux.sh
//   run:   dist-m2-metal-linux/a830-emit-replay-host <dump1.bin> [more.bin ...]

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "a830_pm4/a830_emit_dump.h"
#include "a830_pm4/a830_pm4_encoder.h"
#include "a830_pm4/descriptors_a830.h"

namespace {

bool read_file(const char *path, std::vector<uint8_t> &out) {
    FILE *f = std::fopen(path, "rb");
    if (!f) return false;
    uint8_t buf[65536];
    size_t n = 0u;
    while ((n = std::fread(buf, 1u, sizeof(buf), f)) > 0u) {
        out.insert(out.end(), buf, buf + n);
    }
    std::fclose(f);
    return true;
}

int replay_ib01(const char *path, const std::vector<uint8_t> &d) {
    if (d.size() < sizeof(A830EmitDumpIb01Header)) {
        std::printf("%s: truncated A830IB01 header (%zu bytes)\n", path, d.size());
        return 1;
    }
    A830EmitDumpIb01Header hdr{};
    std::memcpy(&hdr, d.data(), sizeof(hdr));
    const uint64_t ib1_bytes = static_cast<uint64_t>(hdr.ib1Dwords) * 4ULL;
    const uint64_t ib2_bytes = static_cast<uint64_t>(hdr.ib2Dwords) * 4ULL;
    if (sizeof(hdr) + ib1_bytes + ib2_bytes > d.size() ||
        hdr.ib1Dwords > (UINT32_MAX / 4u) ||
        hdr.ib2Dwords > (UINT32_MAX / 4u)) {
        std::printf("%s: malformed A830IB01 body (ib1Dw=%u ib2Dw=%u file=%zu)\n",
                    path, hdr.ib1Dwords, hdr.ib2Dwords, d.size());
        return 1;
    }
    uint32_t pkt_cnt = 0u;
    a830_status_t vst = A830_OK;
    if (hdr.ib1Dwords > 0u) {
        std::vector<uint32_t> ib1(hdr.ib1Dwords);
        std::memcpy(ib1.data(), d.data() + sizeof(hdr), static_cast<size_t>(ib1_bytes));
        vst = a830_pm4_validate(ib1.data(), hdr.ib1Dwords, &pkt_cnt);
    }
    std::printf("%s: format=A830IB01 device_status=%d host_validate=%d pkts=%u "
                "ib1Dw=%u ib2Dw=%u segs=%u passes=%u draws=%u maxDw=%u "
                "batchId=%llu ib1Iova=0x%llx flags=0x%x\n",
                path, hdr.emitStatus, static_cast<int>(vst), pkt_cnt,
                hdr.ib1Dwords, hdr.ib2Dwords, hdr.segCount, hdr.passCount,
                hdr.drawCount, hdr.maxDwordsPerIb,
                static_cast<unsigned long long>(hdr.batchId),
                static_cast<unsigned long long>(hdr.firstIb1Iova), hdr.flags);
    return (vst == A830_OK && hdr.emitStatus == 0) ? 0 : 1;
}

int replay_tx01(const char *path, const std::vector<uint8_t> &d) {
    if (d.size() < sizeof(A830EmitDumpTx01)) {
        std::printf("%s: truncated A830TX01 dump (%zu bytes)\n", path, d.size());
        return 1;
    }
    A830EmitDumpTx01 tx{};
    std::memcpy(&tx, d.data(), sizeof(tx));
    const uint8_t swz[4] = {
        static_cast<uint8_t>(tx.swizzle & 0xFFu),
        static_cast<uint8_t>((tx.swizzle >> 8) & 0xFFu),
        static_cast<uint8_t>((tx.swizzle >> 16) & 0xFFu),
        static_cast<uint8_t>((tx.swizzle >> 24) & 0xFFu),
    };
    uint32_t dw[16]{};
    const A830EmitStatus st = a830_pack_texture_descriptor_ex(&tx.params, swz, 0.0f, dw);
    std::printf("%s: format=A830TX01 device_status=%d host_status=%d site=%s ci=-1 op=0 "
                "mtlFmt=%u pixelFmt=%u layout=%u type=%u %ux%u stride=%u swizzle=0x%08x flags=0x%x "
                "dw0=0x%08x dw1=0x%08x dw2=0x%08x dw3=0x%08x\n",
                path, tx.status, static_cast<int>(st),
                (st == A830_EMIT_OK) ? "-" : "nm_a830_pack_texture_descriptor_ex",
                tx.mtlFmt, tx.params.pixel_format, tx.params.layout, tx.params.tex_type,
                tx.params.width, tx.params.height, tx.params.stride_bytes,
                tx.swizzle, tx.flags, dw[0], dw[1], dw[2], dw[3]);
    return (st == A830_EMIT_OK) ? 0 : 1;
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <emit-fail.bin | tex-fail.bin> ...\n", argv[0]);
        return 2;
    }
    int failures = 0;
    for (int i = 1; i < argc; ++i) {
        std::vector<uint8_t> d;
        if (!read_file(argv[i], d) || d.size() < 8u) {
            std::printf("%s: unreadable or too small\n", argv[i]);
            ++failures;
            continue;
        }
        if (std::memcmp(d.data(), A830_EMIT_DUMP_MAGIC_IB01, 8u) == 0) {
            failures += replay_ib01(argv[i], d);
        } else if (std::memcmp(d.data(), A830_EMIT_DUMP_MAGIC_TX01, 8u) == 0) {
            failures += replay_tx01(argv[i], d);
        } else {
            std::printf("%s: unrecognized dump magic\n", argv[i]);
            ++failures;
        }
    }
    return (failures == 0) ? 0 : 1;
}
