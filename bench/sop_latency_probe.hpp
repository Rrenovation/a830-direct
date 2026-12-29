// SPDX-License-Identifier: MIT
//
// sop_latency_probe.hpp -- On-device & host-verifiable `sop - sub` and
// `eop - sub` submission latency probe for A830Direct (SM8750 / Adreno 830v2).
//
// Measures the exact submission-to-GPU-execution latency against the
// 19.2 MHz GMU always-on clock (or wall-clock ns):
//   - Legacy K90 Gallium/IOKit baseline: ~700 us
//   - A830Direct target:                 < 50 us (0 syscalls while awake)
//
// Computes exact Min / P50 / P95 / P99 / Max / Mean plus zero-syscall ratio.
#pragma once

#include "a830_ring_abi.h"

#include <algorithm>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <vector>

namespace a830::probe {

inline constexpr double kSm8750AoFreqMhz = 19.2; // 19.2 MHz crystal ticks -> 1 us = 19.2 ticks

inline constexpr double aoTicksToUs(uint64_t ticks) noexcept {
    return static_cast<double>(ticks) / kSm8750AoFreqMhz;
}

struct LatencySample {
    double sopUs        = 0.0; // Submit -> GPU CP Start-Of-Pipe (us)
    double eopUs        = 0.0; // Submit -> GPU CP End-Of-Pipe (us)
    bool   rangDoorbell = false;
};

struct LatencySummary {
    uint32_t count            = 0u;
    uint32_t doorbellSyscalls = 0u;
    double   zeroSyscallPct   = 0.0;
    double   sopMinUs         = 0.0;
    double   sopP50Us         = 0.0;
    double   sopP95Us         = 0.0;
    double   sopP99Us         = 0.0;
    double   sopMaxUs         = 0.0;
    double   sopMeanUs        = 0.0;
    double   eopP50Us         = 0.0;
    double   eopP99Us         = 0.0;
    bool     meetsTarget50Us  = false;
};

inline double percentileSorted(const std::vector<double> &sorted, double p) noexcept {
    if (sorted.empty()) return 0.0;
    const double idxF = (p / 100.0) * static_cast<double>(sorted.size() - 1u);
    const size_t idx  = static_cast<size_t>(idxF + 0.5);
    return sorted[idx < sorted.size() ? idx : (sorted.size() - 1u)];
}

inline LatencySummary summarizeLatencySamples(const std::vector<LatencySample> &samples,
                                              double targetP99Us = 50.0) {
    LatencySummary out{};
    if (samples.empty()) return out;

    std::vector<double> sops;
    std::vector<double> eops;
    sops.reserve(samples.size());
    eops.reserve(samples.size());

    double sumSop = 0.0;
    uint32_t doorbells = 0u;
    for (const auto &s : samples) {
        sops.push_back(s.sopUs);
        eops.push_back(s.eopUs);
        sumSop += s.sopUs;
        if (s.rangDoorbell) doorbells++;
    }
    std::sort(sops.begin(), sops.end());
    std::sort(eops.begin(), eops.end());

    out.count            = static_cast<uint32_t>(samples.size());
    out.doorbellSyscalls = doorbells;
    out.zeroSyscallPct   = 100.0 * static_cast<double>(out.count - doorbells) /
                           static_cast<double>(out.count);
    out.sopMinUs         = sops.front();
    out.sopP50Us         = percentileSorted(sops, 50.0);
    out.sopP95Us         = percentileSorted(sops, 95.0);
    out.sopP99Us         = percentileSorted(sops, 99.0);
    out.sopMaxUs         = sops.back();
    out.sopMeanUs        = sumSop / static_cast<double>(out.count);
    out.eopP50Us         = percentileSorted(eops, 50.0);
    out.eopP99Us         = percentileSorted(eops, 99.0);
    out.meetsTarget50Us  = (out.sopP99Us < targetP99Us);
    return out;
}

inline void printLatencyReport(const char *modeLabel, const LatencySummary &s) {
    printf("===================================================================\n");
    printf("A830Direct `sop - sub` Latency Probe [%s]\n", modeLabel ? modeLabel : "unknown");
    printf("  Samples        : %u  (0-syscall ratio: %.2f%%, doorbells: %u)\n",
           s.count, s.zeroSyscallPct, s.doorbellSyscalls);
    printf("  sop - sub (us) : min=%.2f  p50=%.2f  p95=%.2f  p99=%.2f  max=%.2f  mean=%.2f\n",
           s.sopMinUs, s.sopP50Us, s.sopP95Us, s.sopP99Us, s.sopMaxUs, s.sopMeanUs);
    printf("  eop - sub (us) : p50=%.2f  p99=%.2f\n", s.eopP50Us, s.eopP99Us);
    printf("  Verdict        : %s (target P99 < 50.0 us vs legacy ~700 us)\n",
           s.meetsTarget50Us ? "PASS" : "ABOVE_TARGET");
    printf("===================================================================\n");
}

} // namespace a830::probe
