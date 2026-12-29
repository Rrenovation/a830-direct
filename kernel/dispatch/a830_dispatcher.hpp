// SPDX-License-Identifier: MIT
//
// a830_dispatcher.hpp -- Single-point lock-free SPSC submit-ring consumer &
// coalesced HWSCHED HFI feeder for SM8750 Adreno 830v2.
//
// Eliminates:
//   - Global `gGPULock` serialization across unrelated processes
//   - Per-submit heap allocation (`IONew`) and `copyin`
//   - Synchronous GPU drain for frequency scaling on submit hot path
//   - Per-submission uncoalesced GMU doorbell MMIO thrashing
//
// Features:
//   - Strict RB0 (compositor) priority over RB1 (apps)
//   - Cross-slot Per-Surface RAW hazard deferral (only stalls the dependent slot)
//   - Adaptive poll -> sleep Dekker handshake (0 syscall submit when active)
//   - Selective recovery replay with per-process TTBR0/ASID re-registration and
//     3-strike PID isolation (RB0 compositor exempt).
#pragma once

#include "a830_ring_abi.h"
#include "a830_smmu_regs.hpp"
#include "a830_hwsched_queue.hpp"
#include "a830_surface_fence.hpp"

#include <stdint.h>
#include <stddef.h>

namespace a830::dispatch {

struct DrainResult {
    uint32_t submitted     = 0u;
    uint32_t deferred      = 0u;
    uint32_t rejected      = 0u;
    uint32_t doorbellMask  = 0u;
    bool     enteredSleep  = false;
};

struct RecoveryResult {
    uint32_t droppedGuilty = 0u;
    uint32_t replayed      = 0u;
    uint32_t bannedPids    = 0u;
    uint32_t newEpoch      = 0u;
};

// HwBackend concept:
//   void     ringDoorbell(uint32_t bitMask);
//   uint64_t readGpuAoTs();
//   uint32_t currentFreqMhz();
//   bool     registerContext(const a830::smmu::Hfi128RegisterContext &reg);
//   bool     forceOffAndRestart();
template <typename HwBackend>
class A830Dispatcher {
public:
    static constexpr uint32_t kMaxSlots             = 16u; // Slot 0 = RB0, Slots 1..15 = RB1
    static constexpr uint32_t kDefaultMaxInflight   = 12u;
    static constexpr uint64_t kDefaultAdaptivePollNs = 250000ULL; // 250 us zero-syscall window
    static constexpr uint32_t kStrikeLimit          = 3u;
    static constexpr uint64_t kStrikeWindowNs       = 60000000000ULL; // 60 s

    struct ContextBinding {
        uint32_t         slot            = 0u;
        int32_t          pid             = 0;
        bool             isCompositor    = false;
        uint16_t         asid            = 0u;
        uint64_t         ttbr0RootPa     = 0ULL;
        uint64_t         vaStart         = a830::smmu::kTtbr0VaStart;
        uint64_t         vaEnd           = a830::smmu::kTtbr0VaEnd;
        A830SubmitRing  *submitRing      = nullptr;
        A830HwTimestamps *hwTimestamps   = nullptr;
        A830StatPage    *statPage        = nullptr;
        uint32_t        *hwQueueWords    = nullptr;
        uint32_t         hwQueueGmuAddr  = 0u;
    };

    explicit A830Dispatcher(HwBackend &hw) : hw_(hw) {}

    void setAdaptivePollNs(uint64_t ns) { adaptivePollNs_ = ns; }
    void setMaxInflight(uint32_t depth) {
        maxInflight_ = (depth >= 1u && depth <= kMaxInflightPerSlot) ? depth : kDefaultMaxInflight;
    }

    bool attachSlot(const ContextBinding &b) {
        if (b.slot >= kMaxSlots || !b.submitRing || !b.hwTimestamps || !b.statPage || !b.hwQueueWords) {
            return false;
        }
        if (b.isCompositor && b.slot != 0u) {
            return false;
        }
        if (!b.isCompositor && b.slot == 0u) {
            return false;
        }
        SlotState &st = slots_[b.slot];
        if (st.active) {
            return false;
        }
        if (isPidBanned(b.pid) && !b.isCompositor) {
            return false;
        }

        const uint32_t hwCtxId = b.slot + 1u;
        st = SlotState{};
        st.active       = true;
        st.binding      = b;
        st.queue.init(hwCtxId, b.isCompositor, b.hwQueueWords, b.hwQueueGmuAddr);

        const auto reg = a830::smmu::packHfi128ContextReg(
            hwCtxId, st.queue.ctxFlags(), b.ttbr0RootPa, b.asid, a830::smmu::kCbGpu);
        if (!hw_.registerContext(reg)) {
            st.active = false;
            return false;
        }

        // Initialize userspace-visible RO stat page
        b.statPage->magic          = A830_ABI_MAGIC;
        b.statPage->abi_version    = A830_ABI_VERSION;
        b.statPage->done_fence     = 0ULL;
        b.statPage->gpu_ao_ts      = hw_.readGpuAoTs();
        b.statPage->kmd_state      = sleeping_ ? A830_KMD_SLEEPING : A830_KMD_POLLING;
        b.statPage->gpu_freq_mhz   = hw_.currentFreqMhz();
        b.statPage->recovery_epoch = recoveryEpoch_;
        b.statPage->fault_count    = 0u;
        b.statPage->last_sop_sub_us = 0ULL;

        b.hwTimestamps->sop_ts = 0u;
        b.hwTimestamps->eop_ts = 0u;
        return true;
    }

    void detachSlot(uint32_t slot) {
        if (slot >= kMaxSlots) return;
        slots_[slot].active = false;
        slots_[slot].hasStashed = false;
    }

    // Called when userspace invokes A830_METHOD_RING_DOORBELL while KMD was sleeping.
    void wakeFromDoorbell(uint64_t nowNs) {
        sleeping_       = false;
        lastActivityNs_ = nowNs;
        broadcastKmdState(A830_KMD_POLLING);
    }

    bool isSleeping() const { return sleeping_; }
    uint32_t recoveryEpoch() const { return recoveryEpoch_; }
    const SurfaceFenceTable &surfaceFences() const { return surfaceFences_; }

    bool isPidBanned(int32_t pid) const {
        if (pid <= 0) return false;
        for (uint32_t i = 0; i < kMaxStrikePids; ++i) {
            if (strikes_[i].pid == pid && strikes_[i].banned) {
                return true;
            }
        }
        return false;
    }

    void forgetPid(int32_t pid) {
        if (pid <= 0) return;
        for (uint32_t i = 0; i < kMaxStrikePids; ++i) {
            if (strikes_[i].pid == pid) {
                strikes_[i] = PidStrike{};
            }
        }
    }

    // Single non-blocking drain pass over all active slots.
    // Strict priority: Slot 0 (RB0 compositor) is drained first, then round-robin RB1 slots.
    DrainResult drainOnce(uint64_t nowNs) {
        DrainResult res{};
        const uint64_t aoTs = hw_.readGpuAoTs();
        const uint32_t freq = hw_.currentFreqMhz();

        // 1. Update retired fences directly from hardware `s->timestamps->eop_ts` (0 MMIO reads).
        for (uint32_t i = 0; i < kMaxSlots; ++i) {
            if (!slots_[i].active) continue;
            retireSlot(slots_[i], aoTs, freq);
        }

        // 2. Drain Slot 0 (RB0 compositor) first for lowest display latency.
        if (slots_[0].active) {
            drainSlot(slots_[0], nowNs, res);
        }

        // 3. Round-robin RB1 slots (1..15) so no single app starves others.
        for (uint32_t step = 0; step < kMaxSlots - 1u; ++step) {
            const uint32_t idx = 1u + ((rrCursor_ + step) % (kMaxSlots - 1u));
            if (!slots_[idx].active) continue;
            drainSlot(slots_[idx], nowNs, res);
        }
        rrCursor_ = (rrCursor_ + 1u) % (kMaxSlots - 1u);

        // 4. Coalesced GMU doorbell: at most ONE MMIO write per drain pass!
        if (res.doorbellMask != 0u) {
            hw_.ringDoorbell(res.doorbellMask);
            lastActivityNs_ = nowNs;
            if (sleeping_) {
                sleeping_ = false;
                broadcastKmdState(A830_KMD_POLLING);
            }
            return res;
        }

        // 5. Adaptive poll -> sleep transition with race-free Dekker re-check.
        if (!sleeping_ && res.deferred == 0u &&
            lastActivityNs_ != 0ULL && nowNs >= lastActivityNs_ &&
            (nowNs - lastActivityNs_) >= adaptivePollNs_) {
            broadcastKmdState(A830_KMD_SLEEPING);
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (!anyPendingWork()) {
                sleeping_        = true;
                res.enteredSleep = true;
            } else {
                // Userspace pushed concurrently right as we marked SLEEPING: stay awake!
                broadcastKmdState(A830_KMD_POLLING);
            }
        }
        return res;
    }

    // Selective GPU hang recovery & replay:
    //   1. Identify guilty submission(s) where hardware EOP < SOP (started but stalled).
    //   2. Drop ONLY the guilty submission; preserve all subsequent healthy queued submissions.
    //   3. Apply 3-strike PID ban (compositor RB0 is always exempt).
    //   4. Invoke 8-step GX/GBIF/RSCC hardware reset, re-register surviving contexts with
    //      their per-process TTBR0 + ASID, and replay surviving submissions.
    RecoveryResult recoverAndReplay(uint64_t nowNs) {
        RecoveryResult out{};
        broadcastKmdState(A830_KMD_RECOVERING);

        uint32_t replayFirst[kMaxSlots]{};
        uint32_t completedTs[kMaxSlots]{};
        bool     anyKnownGuilty = false;
        bool     outstanding[kMaxSlots]{};
        uint32_t sop[kMaxSlots]{};
        uint32_t eop[kMaxSlots]{};

        for (uint32_t i = 0; i < kMaxSlots; ++i) {
            if (!slots_[i].active) continue;
            const uint32_t last = slots_[i].queue.lastHwTs();
            completedTs[i] = last;
            eop[i] = __atomic_load_n(&slots_[i].binding.hwTimestamps->eop_ts, __ATOMIC_ACQUIRE);
            sop[i] = __atomic_load_n(&slots_[i].binding.hwTimestamps->sop_ts, __ATOMIC_ACQUIRE);
            outstanding[i] = (last != 0u) && hwTsBefore(eop[i], last);
            if (outstanding[i] && hwTsBefore(eop[i], sop[i])) {
                anyKnownGuilty = true;
            }
        }

        for (uint32_t i = 0; i < kMaxSlots; ++i) {
            if (!slots_[i].active || !outstanding[i]) continue;
            const uint32_t first = hwTsNext(eop[i]);
            const uint32_t last  = slots_[i].queue.lastHwTs();
            if (hwTsBefore(eop[i], sop[i]) || !anyKnownGuilty) {
                // Guilty submission `first` is dropped
                out.droppedGuilty++;
                slots_[i].binding.statPage->fault_count++;
                if (recordStrike(slots_[i].binding.pid, slots_[i].binding.isCompositor, nowNs)) {
                    out.bannedPids++;
                }
                if (first != last) {
                    replayFirst[i] = hwTsNext(first);
                    completedTs[i] = first;
                }
            } else {
                // Innocent slot: replay everything from `first`..`last`
                replayFirst[i] = first;
                completedTs[i] = eop[i];
            }
        }

        // Perform 8-step hardware force-off and restart
        if (!hw_.forceOffAndRestart()) {
            broadcastKmdState(A830_KMD_FAULTED);
            return out;
        }

        recoveryEpoch_++;
        out.newEpoch = recoveryEpoch_;
        surfaceFences_.recordRecovery(recoveryEpoch_);

        uint32_t doorbellMask = 0u;
        for (uint32_t i = 0; i < kMaxSlots; ++i) {
            if (!slots_[i].active) continue;
            SlotState &st = slots_[i];
            st.queue.resetQueuePointers();
            __atomic_store_n(&st.binding.hwTimestamps->sop_ts, completedTs[i], __ATOMIC_RELEASE);
            __atomic_store_n(&st.binding.hwTimestamps->eop_ts, completedTs[i], __ATOMIC_RELEASE);
            st.binding.statPage->recovery_epoch = recoveryEpoch_;

            // If this app's PID just crossed 3 strikes, isolate it instead of re-registering.
            if (!st.binding.isCompositor && isPidBanned(st.binding.pid)) {
                st.isolated = true;
                st.binding.statPage->kmd_state = A830_KMD_FAULTED;
                continue;
            }

            const auto reg = a830::smmu::packHfi128ContextReg(
                st.queue.hwCtxId(), st.queue.ctxFlags(),
                st.binding.ttbr0RootPa, st.binding.asid, a830::smmu::kCbGpu);
            if (!hw_.registerContext(reg)) {
                st.isolated = true;
                st.binding.statPage->kmd_state = A830_KMD_FAULTED;
                continue;
            }

            // Replay surviving in-flight submissions in exact original timestamp order
            if (replayFirst[i] != 0u) {
                const uint32_t last = st.queue.lastHwTs();
                for (uint32_t ts = replayFirst[i]; ; ts = hwTsNext(ts)) {
                    const InflightRecord *rec = st.queue.findInflight(ts);
                    if (rec) {
                        const uint32_t pub = st.queue.publish(
                            rec->ibIova, rec->ibDwords, rec->ibCount,
                            rec->fenceSeq, (rec->flags & kHfiCtxNotifyBit) != 0u,
                            rec->submitTsNs, ts);
                        if (pub != 0u) {
                            doorbellMask |= st.queue.doorbellBit();
                            out.replayed++;
                        }
                    }
                    if (ts == last) break;
                }
            }
        }

        if (doorbellMask != 0u) {
            hw_.ringDoorbell(doorbellMask);
        }
        sleeping_       = false;
        lastActivityNs_ = nowNs;
        broadcastKmdState(A830_KMD_POLLING);
        return out;
    }

private:
    static constexpr uint32_t kMaxStrikePids = 16u;

    struct SlotState {
        bool             active     = false;
        bool             isolated   = false;
        bool             hasStashed = false;
        A830SubmitSlot   stashed{};
        ContextBinding   binding{};
        HwschedSlotQueue queue{};
    };

    struct PidStrike {
        int32_t  pid    = 0;
        bool     banned = false;
        uint32_t count  = 0u;
        uint64_t atNs[kStrikeLimit]{};
    };

    void retireSlot(SlotState &st, uint64_t aoTs, uint32_t freqMhz) {
        const uint32_t eop = __atomic_load_n(&st.binding.hwTimestamps->eop_ts, __ATOMIC_ACQUIRE);
        const uint64_t prev = st.binding.statPage->done_fence;
        const uint64_t done = st.queue.retiredFenceForEop(eop, prev);
        if (done != prev) {
            __atomic_store_n(&st.binding.statPage->done_fence, done, __ATOMIC_RELEASE);
        }
        st.binding.statPage->gpu_ao_ts    = aoTs;
        st.binding.statPage->gpu_freq_mhz = freqMhz;
    }

    bool isCrossSlotHazardPending(const A830SubmitSlot &s, uint32_t readerSlot) const {
        if ((s.flags & A830_SUBMIT_HAS_WAIT_SURFACE) == 0u || s.wait_surface_id == 0u) {
            return false;
        }
        SurfaceWriteRef w{};
        if (!surfaceFences_.needsCrossSlotWait(s.wait_surface_id, readerSlot, &w)) {
            return false;
        }
        if (w.slot >= kMaxSlots || !slots_[w.slot].active || slots_[w.slot].isolated) {
            return false;
        }
        const uint32_t writerEop = __atomic_load_n(&slots_[w.slot].binding.hwTimestamps->eop_ts, __ATOMIC_ACQUIRE);
        return hwTsBefore(writerEop, w.hwTs);
    }

    void drainSlot(SlotState &st, uint64_t nowNs, DrainResult &res) {
        if (st.isolated) return;
        const uint32_t eop = __atomic_load_n(&st.binding.hwTimestamps->eop_ts, __ATOMIC_ACQUIRE);

        while (st.queue.inflightCount(eop) < maxInflight_) {
            A830SubmitSlot s{};
            if (st.hasStashed) {
                s = st.stashed;
            } else {
                if (!a830_ring_pop(st.binding.submitRing, &s)) {
                    break;
                }
                if (!a830_validate_submit_slot(&s, st.binding.vaStart, st.binding.vaEnd)) {
                    res.rejected++;
                    st.binding.statPage->fault_count++;
                    continue;
                }
            }

            if (isCrossSlotHazardPending(s, st.binding.slot)) {
                st.stashed    = s;
                st.hasStashed = true;
                res.deferred++;
                break; // Defer ONLY this slot; other contexts keep flowing!
            }

            uint64_t iovas[kMaxIbsPerIssue]{ s.ib1_iova, s.ib2_iova };
            uint32_t dwords[kMaxIbsPerIssue]{ s.ib1_dwords, s.ib2_dwords };
            const uint32_t ibCount = (s.ib2_dwords != 0u) ? 2u : 1u;

            if (!st.queue.hasQueueRoom(ibCount)) {
                st.stashed    = s;
                st.hasStashed = true;
                res.deferred++;
                break;
            }

            const uint32_t hwTs = st.queue.publish(
                iovas, dwords, ibCount, s.fence_seq,
                (s.flags & A830_SUBMIT_NOTIFY_IRQ) != 0u,
                s.submit_ts_ns ? s.submit_ts_ns : nowNs);
            if (hwTs == 0u) {
                st.stashed    = s;
                st.hasStashed = true;
                res.deferred++;
                break;
            }

            st.hasStashed = false;
            __atomic_store_n(&st.binding.submitRing->hdr.hw_submitted_ts, hwTs, __ATOMIC_RELEASE);
            if (s.target_surface_id != 0ULL) {
                surfaceFences_.recordWrite(s.target_surface_id, st.binding.slot, hwTs, s.fence_seq);
            }
            res.submitted++;
            res.doorbellMask |= st.queue.doorbellBit();
        }
    }

    bool anyPendingWork() const {
        for (uint32_t i = 0; i < kMaxSlots; ++i) {
            if (!slots_[i].active || slots_[i].isolated) continue;
            if (slots_[i].hasStashed) return true;
            const auto *ring = slots_[i].binding.submitRing;
            const uint32_t r = __atomic_load_n(&ring->hdr.read_idx, __ATOMIC_ACQUIRE);
            const uint32_t w = __atomic_load_n(&ring->hdr.write_idx, __ATOMIC_ACQUIRE);
            if (r != w) return true;
        }
        return false;
    }

    void broadcastKmdState(uint32_t state) {
        for (uint32_t i = 0; i < kMaxSlots; ++i) {
            if (!slots_[i].active || slots_[i].isolated) continue;
            __atomic_store_n(&slots_[i].binding.statPage->kmd_state, state, __ATOMIC_RELEASE);
        }
    }

    bool recordStrike(int32_t pid, bool isCompositor, uint64_t nowNs) {
        if (pid <= 0 || isCompositor) return false;
        PidStrike *e = nullptr;
        PidStrike *spare = &strikes_[0];
        for (uint32_t i = 0; i < kMaxStrikePids; ++i) {
            if (strikes_[i].pid == pid) {
                e = &strikes_[i];
                break;
            }
            if (strikes_[i].pid == 0) {
                spare = &strikes_[i];
            }
        }
        if (!e) {
            e = spare;
            *e = PidStrike{};
            e->pid = pid;
        }
        e->atNs[e->count++ % kStrikeLimit] = nowNs;
        if (e->count >= kStrikeLimit && !e->banned) {
            const uint64_t oldest = e->atNs[e->count % kStrikeLimit];
            if (nowNs >= oldest && (nowNs - oldest) < kStrikeWindowNs) {
                e->banned = true;
                return true;
            }
        }
        return false;
    }

    HwBackend         &hw_;
    SlotState          slots_[kMaxSlots]{};
    SurfaceFenceTable  surfaceFences_{};
    PidStrike          strikes_[kMaxStrikePids]{};
    uint32_t           rrCursor_       = 0u;
    uint32_t           maxInflight_    = kDefaultMaxInflight;
    uint64_t           adaptivePollNs_ = kDefaultAdaptivePollNs;
    uint64_t           lastActivityNs_ = 0ULL;
    uint32_t           recoveryEpoch_  = 0u;
    bool               sleeping_       = false;
};

} // namespace a830::dispatch
