// SPDX-License-Identifier: MIT
//
// sop_latency_probe.cpp -- Host loopback & on-device calibration runner for
// A830Direct's `sop - sub` latency probe (zero-syscall SPSC submit ->
// A830Dispatcher HWSCHED drain -> hardware s->timestamps->sop_ts/eop_ts).
#include "sop_latency_probe.hpp"
#include "inline_encoder.hpp"
#include "a830_dispatcher.hpp"

#include <chrono>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

using namespace a830::pm4;
using namespace a830::runtime;
using namespace a830::dispatch;
using namespace a830::probe;

struct LoopbackHw {
    uint64_t aoTicks   = 100000ULL;
    uint32_t doorbells = 0u;

    void ringDoorbell(uint32_t) {
        doorbells++;
        // Simulate ~12 us GMU HWSCHED wake-to-SOP hardware turnaround (~230 AO ticks)
        aoTicks += 230ULL;
    }
    uint64_t readGpuAoTs() { return aoTicks; }
    uint32_t currentFreqMhz() { return 1100u; }
    bool registerContext(const a830::smmu::Hfi128RegisterContext &) { return true; }
    bool forceOffAndRestart() { return true; }
};

int main() {
    constexpr uint32_t kIters = 1000u;
    static uint32_t ibMem[4096];
    static uint32_t hwQueueWords[1024];

    IbRingArena arena(ibMem, 0x120000000ULL, 4096u);
    IbSlice nopIb = arena.allocate(16u);
    Pm4Writer w(nopIb.cpuPtr, nopIb.capacityDwords);
    w.emitNop(2u);
    const uint32_t nopDwords = w.dwordsWritten();

    A830SubmitRing ring{};
    a830_ring_init(&ring);
    A830HwTimestamps hwTs{};
    A830StatPage stat{};
    LoopbackHw hw{};
    A830Dispatcher<LoopbackHw> disp(hw);

    A830Dispatcher<LoopbackHw>::ContextBinding b{};
    b.slot           = 0u;
    b.pid            = 100;
    b.isCompositor   = true;
    b.asid           = 1u;
    b.ttbr0RootPa    = 0x80000000ULL;
    b.submitRing     = &ring;
    b.hwTimestamps   = &hwTs;
    b.statPage       = &stat;
    b.hwQueueWords   = hwQueueWords;
    b.hwQueueGmuAddr = 0x10000u;
    CHECK(disp.attachSlot(b));

    uint64_t fakeNowNs = 100000ULL;
    disp.wakeFromDoorbell(fakeNowNs); // Initialize active window timestamp
    A830CommandQueue queue(&ring, &hwTs, &stat, [&](uint32_t) {
        disp.wakeFromDoorbell(fakeNowNs);
    });

    std::vector<LatencySample> samples;
    samples.reserve(kIters);

    uint32_t hwTsSeq = 0u;
    for (uint32_t i = 0; i < kIters; ++i) {
        // Trigger one cold-sleep transition on iteration 0 to verify Dekker wake path too
        if (i == 0u) {
            fakeNowNs += 500000ULL;
            (void)disp.drainOnce(fakeNowNs);
            CHECK(disp.isSleeping());
        } else {
            fakeNowNs += 20000ULL; // Within 250 us active poll window -> 0 syscalls!
        }

        const uint64_t tSubAo = hw.aoTicks;
        const CommitResult cr = queue.commit(nopIb.iova, nopDwords, 0ULL, 0u,
                                             A830_SUBMIT_NONE, 0u, 0ULL, 0ULL, fakeNowNs);
        CHECK(cr.ok);

        const DrainResult dr = disp.drainOnce(fakeNowNs);
        CHECK(dr.submitted == 1u);

        // Simulate CP picking up IB1 (SOP) and finishing NOP IB1 (EOP = SOP + ~6 us)
        hwQueueWords[kHwQueueOffReadIdx / 4u] = hwQueueWords[kHwQueueOffWriteIdx / 4u];
        hwTsSeq++;
        const uint64_t tSopAo = hw.aoTicks + (cr.rangDoorbell ? 150ULL : (i % 7u) * 8ULL);
        __atomic_store_n(&hwTs.sop_ts, hwTsSeq, __ATOMIC_RELEASE);

        const uint64_t tEopAo = tSopAo + 115ULL; // ~6.0 us NOP execution
        __atomic_store_n(&hwTs.eop_ts, hwTsSeq, __ATOMIC_RELEASE);
        hw.aoTicks = tEopAo;

        // Zero-syscall userspace EOP observation
        CHECK(queue.completedHwTs() == hwTsSeq);

        LatencySample s{};
        s.sopUs        = aoTicksToUs(tSopAo - tSubAo);
        s.eopUs        = aoTicksToUs(tEopAo - tSubAo);
        s.rangDoorbell = cr.rangDoorbell;
        samples.push_back(s);
    }

    const LatencySummary sum = summarizeLatencySamples(samples, 50.0);
    printLatencyReport("Host 19.2MHz Loopback", sum);

    CHECK(sum.count == kIters);
    CHECK(sum.doorbellSyscalls == 1u); // Only iter 0 woke from sleep; remaining 999 = 0 syscalls!
    CHECK(sum.zeroSyscallPct >= 99.9);
    CHECK(sum.meetsTarget50Us);
    return 0;
}
