// SPDX-License-Identifier: MIT
//
// a830_pagetable.hpp -- Clean-room ARMv8 Stage-1 39-bit Split TTBR0/TTBR1
// page table engine and per-process VA allocator for SM8750 Adreno 830v2.
//
// Key capabilities:
//   - Strict 2 MiB L2 Block promotion for aligned >= 2 MiB physical runs.
//   - Safe partial-unmap & partial-overwrite split (2 MiB Block -> 512x 4 KiB L3).
//   - OOM rollback on map failure: leaves zero half-mapped valid PTEs.
//   - Native TTBR0 (per-process, nG=1, MAIR idx3 0xF4 LLCC) vs TTBR1 (global, nG=0).
//   - Per-process VA allocator with 2 MiB large-BO alignment and zero 4 GiB
//     boundary crossing for IB1 command buffers.
//   - Zero IOKit/XNU header dependencies: compiles identically in XNU and host tests.
#pragma once

#include "a830_smmu_regs.hpp"
#include <stdint.h>
#include <stddef.h>

namespace a830::smmu {

enum class TableDomain : uint8_t {
    Ttbr0User   = 0, // [kTtbr0VaStart, kTtbr0VaEnd), nG=1
    Ttbr1Kernel = 1, // [kTtbr1VaStart, 0xFFFFFFFF_FFFFFFFF], nG=0
};

struct WalkResult {
    bool         valid          = false;
    bool         isBlock2M      = false;
    uint64_t     physAddr       = 0;
    uint64_t     rawPte         = 0;
    MemAttr      attr           = MemAttr::NonCacheable;
    Shareability share          = Shareability::NonShareable;
    bool         userAccessible = false;
    bool         readOnly       = false;
    bool         executable     = false;
    bool         nonGlobal      = false;
};

struct MapStats {
    uint64_t l2BlocksMapped = 0;
    uint64_t l3PagesMapped  = 0;
    uint64_t l2BlocksSplit  = 0;
};

// Arena concept required by Stage1Table:
//   uint64_t *pageVa(int idx);
//   uint64_t  pagePhysAt(int idx) const;
//   int       allocPage();                 // returns zeroed 4 KiB table page idx, or -1
//   int       findPageByPhys(uint64_t pa) const;
//   void      publishBarrier();            // dsb ishst / sy + cache clean if non-coherent walker
//
// SegProvider concept required by mapRange:
//   bool nextSegment(uint64_t offsetBytes, uint64_t *outPa, uint64_t *outLenBytes);

template <typename Arena>
class Stage1Table {
public:
    Stage1Table(Arena &arena, TableDomain domain, uint16_t asid = 0)
        : arena_(arena), domain_(domain), asid_(asid) {}

    bool initRoot() {
        if (rootIdx_ >= 0) {
            return true;
        }
        rootIdx_ = arena_.allocPage();
        return rootIdx_ >= 0;
    }

    int         rootIdx() const { return rootIdx_; }
    uint64_t    rootPhys() const { return rootIdx_ >= 0 ? arena_.pagePhysAt(rootIdx_) : 0ULL; }
    uint64_t    encodedTtbr() const {
        return domain_ == TableDomain::Ttbr0User
            ? encodeTtbr0(asid_, rootPhys())
            : (rootPhys() & kPteAddrMask);
    }
    uint16_t    asid() const { return asid_; }
    TableDomain domain() const { return domain_; }
    uint64_t    liveL2Blocks() const { return liveL2Blocks_; }

    // Map [va, va + bytes) from physical segment provider.
    // On failure (invalid input or arena OOM), rolls back every page mapped in this call.
    template <typename SegProvider>
    bool mapRange(uint64_t va,
                  uint64_t bytes,
                  SegProvider &segs,
                  PteSpec spec,
                  bool allow2m = true,
                  MapStats *outStats = nullptr) {
        if (rootIdx_ < 0 || !validateDomainRange(va, bytes)) {
            return false;
        }
        // Enforce domain invariants: TTBR0 must be non-global; TTBR1 must be global & privileged.
        if (domain_ == TableDomain::Ttbr0User) {
            spec.nonGlobal = true;
        } else {
            spec.nonGlobal = false;
            spec.userAccessible = false;
        }

        const uint64_t leafCommon = makeLeafAttrBits(spec);
        const uint64_t l3LeafAttr = leafCommon | kPteL3Page;
        const uint64_t l2BlkAttr  = leafCommon | kPteL2Block;

        uint64_t *l1 = arena_.pageVa(rootIdx_);
        if (!l1) {
            return false;
        }

        uint32_t cachedI1 = UINT32_MAX, cachedI2 = UINT32_MAX;
        uint64_t *cachedL2 = nullptr;
        uint64_t *cachedL3 = nullptr;
        uint64_t mappedBytes = 0;
        MapStats stats{};

        for (uint64_t off = 0; off < bytes;) {
            uint64_t pa = 0, segLen = 0;
            if (!segs.nextSegment(off, &pa, &segLen) ||
                pa == 0 || pa >= kPhysAddrLimit || (pa & kPageMask) != 0 ||
                segLen < kPageSize) {
                rollbackMapped(va, mappedBytes);
                return false;
            }
            uint64_t run = segLen & ~kPageMask;
            if (run > bytes - off) {
                run = bytes - off;
            }
            if (pa + run > kPhysAddrLimit) {
                rollbackMapped(va, mappedBytes);
                return false;
            }

            while (run > 0) {
                const uint64_t curVa = va + off;
                const uint32_t i1 = vaIdx1(curVa);
                const uint32_t i2 = vaIdx2(curVa);
                const uint32_t i3 = vaIdx3(curVa);

                if (i1 != cachedI1) {
                    int l2Idx = getOrAllocChild(l1, i1);
                    if (l2Idx < 0) {
                        rollbackMapped(va, mappedBytes);
                        return false;
                    }
                    cachedI1 = i1;
                    cachedL2 = arena_.pageVa(l2Idx);
                    cachedI2 = UINT32_MAX;
                    cachedL3 = nullptr;
                }

                // Strict 2 MiB L2 Block promotion
                if (allow2m &&
                    (curVa & kBlock2MMask) == 0ULL &&
                    (pa & kBlock2MMask) == 0ULL &&
                    run >= kBlock2MSize &&
                    cachedL2[i2] == 0ULL) {
                    cachedL2[i2] = (pa & ~kBlock2MMask & kPteAddrMask) | l2BlkAttr;
                    liveL2Blocks_++;
                    stats.l2BlocksMapped++;
                    cachedI2 = UINT32_MAX;
                    cachedL3 = nullptr;
                    pa          += kBlock2MSize;
                    off         += kBlock2MSize;
                    run         -= kBlock2MSize;
                    mappedBytes += kBlock2MSize;
                    continue;
                }

                // If overwriting inside an existing 2 MiB L2 Block, split it into 512x 4 KiB L3 first.
                if ((cachedL2[i2] & 3ULL) == kPteL2Block) {
                    uint64_t *newL3 = splitL2Block(cachedL2, i2);
                    if (!newL3) {
                        rollbackMapped(va, mappedBytes);
                        return false;
                    }
                    stats.l2BlocksSplit++;
                    cachedI2 = i2;
                    cachedL3 = newL3;
                }

                if (i2 != cachedI2) {
                    int l3Idx = getOrAllocChild(cachedL2, i2);
                    if (l3Idx < 0) {
                        rollbackMapped(va, mappedBytes);
                        return false;
                    }
                    cachedI2 = i2;
                    cachedL3 = arena_.pageVa(l3Idx);
                }

                const uint64_t pagesInL3  = 512ULL - i3;
                const uint64_t pagesInRun = run >> 12;
                const uint64_t chunkPages = (pagesInRun < pagesInL3) ? pagesInRun : pagesInL3;
                for (uint64_t k = 0; k < chunkPages; ++k) {
                    cachedL3[i3 + k] = ((pa + (k << 12)) & kPteAddrMask) | l3LeafAttr;
                }
                const uint64_t step = chunkPages << 12;
                stats.l3PagesMapped += chunkPages;
                pa          += step;
                off         += step;
                run         -= step;
                mappedBytes += step;
            }
        }

        arena_.publishBarrier();
        if (outStats) {
            *outStats = stats;
        }
        return true;
    }

    // Unmap [va, va + bytes). Safely splits 2 MiB L2 blocks on partial unmap.
    // Returns true if any 2 MiB block was touched/unmapped (caller can choose stride).
    bool unmapRange(uint64_t va, uint64_t bytes, uint64_t *outSplits = nullptr) {
        if (rootIdx_ < 0 || !validateDomainRange(va, bytes)) {
            return false;
        }
        uint64_t *l1 = arena_.pageVa(rootIdx_);
        if (!l1) {
            return false;
        }

        uint32_t cachedI1 = UINT32_MAX, cachedI2 = UINT32_MAX;
        uint64_t *cachedL2 = nullptr;
        uint64_t *cachedL3 = nullptr;
        bool touched2M = false;
        uint64_t splits = 0;

        for (uint64_t off = 0; off < bytes;) {
            const uint64_t curVa = va + off;
            const uint32_t i1 = vaIdx1(curVa);
            const uint32_t i2 = vaIdx2(curVa);
            const uint32_t i3 = vaIdx3(curVa);
            const uint64_t pagesInL3  = 512ULL - i3;
            const uint64_t remPages   = (bytes - off) >> 12;
            const uint64_t chunkPages = (remPages < pagesInL3) ? remPages : pagesInL3;

            if (i1 != cachedI1) {
                cachedI1 = i1;
                cachedI2 = UINT32_MAX;
                cachedL2 = nullptr;
                cachedL3 = nullptr;
                const uint64_t e1 = l1[i1];
                if ((e1 & 3ULL) == kPteTable) {
                    const int l2Idx = arena_.findPageByPhys(e1 & kPteAddrMask);
                    if (l2Idx >= 0) {
                        cachedL2 = arena_.pageVa(l2Idx);
                    }
                }
            }
            if (!cachedL2) {
                off += chunkPages << 12;
                continue;
            }

            const uint64_t e2 = cachedL2[i2];
            if ((e2 & 3ULL) == kPteL2Block) {
                touched2M = true;
                if (i3 == 0u && remPages >= 512ULL) {
                    cachedL2[i2] = 0ULL;
                    if (liveL2Blocks_ > 0) liveL2Blocks_--;
                    cachedI2 = UINT32_MAX;
                    cachedL3 = nullptr;
                    off += kBlock2MSize;
                    continue;
                }
                // Partial unmap inside 2 MiB block: split into 512x 4 KiB L3 entries
                uint64_t *newL3 = splitL2Block(cachedL2, i2);
                if (newL3) {
                    splits++;
                    for (uint64_t k = 0; k < chunkPages; ++k) {
                        newL3[i3 + k] = 0ULL;
                    }
                    cachedI2 = i2;
                    cachedL3 = newL3;
                } else {
                    // OOM emergency fallback: clear entire block rather than leaving stale access
                    cachedL2[i2] = 0ULL;
                    if (liveL2Blocks_ > 0) liveL2Blocks_--;
                }
                off += chunkPages << 12;
                continue;
            }

            if (i2 != cachedI2) {
                cachedI2 = i2;
                cachedL3 = nullptr;
                if ((e2 & 3ULL) == kPteTable) {
                    const int l3Idx = arena_.findPageByPhys(e2 & kPteAddrMask);
                    if (l3Idx >= 0) {
                        cachedL3 = arena_.pageVa(l3Idx);
                    }
                }
            }
            if (cachedL3) {
                for (uint64_t k = 0; k < chunkPages; ++k) {
                    cachedL3[i3 + k] = 0ULL;
                }
            }
            off += chunkPages << 12;
        }

        arena_.publishBarrier();
        if (outSplits) {
            *outSplits = splits;
        }
        return touched2M;
    }

    // Software VA->PA walker for verification and host tests.
    WalkResult translate(uint64_t va) const {
        WalkResult res{};
        if (rootIdx_ < 0 || !validateDomainRange(va & ~kPageMask, kPageSize)) {
            return res;
        }
        const uint64_t *l1 = arena_.pageVa(rootIdx_);
        if (!l1) return res;

        const uint64_t e1 = l1[vaIdx1(va)];
        if ((e1 & 3ULL) != kPteTable) return res;
        const int l2Idx = arena_.findPageByPhys(e1 & kPteAddrMask);
        if (l2Idx < 0) return res;
        const uint64_t *l2 = arena_.pageVa(l2Idx);

        const uint64_t e2 = l2[vaIdx2(va)];
        if ((e2 & 3ULL) == kPteL2Block) {
            res.valid     = true;
            res.isBlock2M = true;
            res.physAddr  = (e2 & ~kBlock2MMask & kPteAddrMask) | (va & kBlock2MMask);
            res.rawPte    = e2;
            decodeAttrs(e2, res);
            return res;
        }
        if ((e2 & 3ULL) != kPteTable) return res;

        const int l3Idx = arena_.findPageByPhys(e2 & kPteAddrMask);
        if (l3Idx < 0) return res;
        const uint64_t *l3 = arena_.pageVa(l3Idx);

        const uint64_t e3 = l3[vaIdx3(va)];
        if ((e3 & 3ULL) != kPteL3Page) return res;

        res.valid     = true;
        res.isBlock2M = false;
        res.physAddr  = (e3 & kPteAddrMask) | (va & kPageMask);
        res.rawPte    = e3;
        decodeAttrs(e3, res);
        return res;
    }

private:
    bool validateDomainRange(uint64_t va, uint64_t bytes) const {
        return domain_ == TableDomain::Ttbr0User
            ? isValidTtbr0Range(va, bytes)
            : isValidTtbr1Range(va, bytes);
    }

    static constexpr uint32_t vaIdx1(uint64_t va) { return static_cast<uint32_t>((va >> 30) & 0x1FFu); }
    static constexpr uint32_t vaIdx2(uint64_t va) { return static_cast<uint32_t>((va >> 21) & 0x1FFu); }
    static constexpr uint32_t vaIdx3(uint64_t va) { return static_cast<uint32_t>((va >> 12) & 0x1FFu); }

    static void decodeAttrs(uint64_t pte, WalkResult &out) {
        out.attr           = static_cast<MemAttr>((pte >> 2) & 7ULL);
        out.share          = static_cast<Shareability>((pte >> 8) & 3ULL);
        out.userAccessible = (pte & kPteApUser) != 0;
        out.readOnly       = (pte & kPteApRo) != 0;
        out.nonGlobal      = (pte & kPteNg) != 0;
        out.executable     = (pte & kPteXnAll) == 0;
    }

    int getOrAllocChild(uint64_t *parent, uint32_t idx) {
        const uint64_t e = parent[idx];
        if ((e & 3ULL) == kPteTable) {
            return arena_.findPageByPhys(e & kPteAddrMask);
        }
        const int childIdx = arena_.allocPage();
        if (childIdx < 0) {
            return -1;
        }
        // Make initialized child visible before installing table pointer.
        arena_.publishBarrier();
        parent[idx] = (arena_.pagePhysAt(childIdx) & kPteAddrMask) | kPteTable;
        return childIdx;
    }

    uint64_t *splitL2Block(uint64_t *l2, uint32_t i2) {
        const uint64_t oldBlk = l2[i2];
        const int l3Idx = arena_.allocPage();
        if (l3Idx < 0) {
            return nullptr;
        }
        uint64_t *newL3 = arena_.pageVa(l3Idx);
        const uint64_t oldBasePa = oldBlk & ~kBlock2MMask & kPteAddrMask;
        const uint64_t oldAttr   = (oldBlk & ~kPteAddrMask & ~3ULL) | kPteL3Page;
        for (uint64_t p = 0; p < 512ULL; ++p) {
            newL3[p] = (oldBasePa + (p << 12)) | oldAttr;
        }
        arena_.publishBarrier();
        l2[i2] = (arena_.pagePhysAt(l3Idx) & kPteAddrMask) | kPteTable;
        if (liveL2Blocks_ > 0) liveL2Blocks_--;
        return newL3;
    }

    void rollbackMapped(uint64_t va, uint64_t mappedBytes) {
        if (mappedBytes > 0) {
            unmapRange(va, mappedBytes);
        }
    }

    Arena      &arena_;
    TableDomain domain_;
    uint16_t    asid_         = 0;
    int         rootIdx_      = -1;
    uint64_t    liveL2Blocks_ = 0;
};

// =========================================================================
// Per-Process TTBR0 Virtual Address Allocator (Free-List, Zero Global Lock)
// =========================================================================
// Guarantees:
//   - 2 MiB alignment when requested or when bytes >= 2 MiB (enables L2 Block promotion).
//   - Never crosses a 4 GiB boundary when `noCross4G == true` (A830 IB1 preemption safety).
//   - Coalesces adjacent free spans on free().
class ProcessVaAllocator {
public:
    static constexpr uint32_t kMaxFreeSpans = 1024u;

    struct Span {
        uint64_t base;
        uint64_t len;
    };

    void init(uint64_t start = kTtbr0VaStart, uint64_t end = kTtbr0VaEnd) {
        count_ = 0;
        if (start < end && ((start | end) & kPageMask) == 0) {
            spans_[0] = Span{start, end - start};
            count_ = 1;
        }
        allocatedBytes_ = 0;
    }

    bool alloc(uint64_t bytes, uint64_t alignment, bool noCross4G, uint64_t *outVa) {
        if (!outVa || bytes == 0 || (bytes & kPageMask) != 0) {
            return false;
        }
        if (alignment < kPageSize) {
            alignment = kPageSize;
        }
        // Power-of-two alignment check
        if ((alignment & (alignment - 1ULL)) != 0) {
            return false;
        }
        if (noCross4G && bytes > kBlock4GSize) {
            return false;
        }

        for (uint32_t i = 0; i < count_; ++i) {
            const uint64_t sBase = spans_[i].base;
            const uint64_t sEnd  = sBase + spans_[i].len;
            uint64_t cand = alignUp(sBase, alignment);

            while (cand >= sBase && cand <= sEnd && bytes <= sEnd - cand) {
                if (!noCross4G || !crosses4GiB(cand, bytes)) {
                    // Split span i into optional prefix [sBase, cand) and suffix [cand + bytes, sEnd)
                    const uint64_t prefixLen = cand - sBase;
                    const uint64_t suffixBase = cand + bytes;
                    const uint64_t suffixLen = sEnd - suffixBase;

                    if (prefixLen > 0 && suffixLen > 0) {
                        if (count_ >= kMaxFreeSpans) {
                            return false;
                        }
                        spans_[i] = Span{sBase, prefixLen};
                        for (uint32_t j = count_; j > i + 1; --j) {
                            spans_[j] = spans_[j - 1];
                        }
                        spans_[i + 1] = Span{suffixBase, suffixLen};
                        count_++;
                    } else if (prefixLen > 0) {
                        spans_[i] = Span{sBase, prefixLen};
                    } else if (suffixLen > 0) {
                        spans_[i] = Span{suffixBase, suffixLen};
                    } else {
                        for (uint32_t j = i; j + 1 < count_; ++j) {
                            spans_[j] = spans_[j + 1];
                        }
                        count_--;
                    }
                    allocatedBytes_ += bytes;
                    *outVa = cand;
                    return true;
                }
                // Candidate crossed a 4 GiB line: jump to the next 4 GiB boundary.
                const uint64_t next4G = (cand | kBlock4GMask) + 1ULL;
                if (next4G <= cand) break;
                cand = alignUp(next4G, alignment);
            }
        }
        return false;
    }

    bool free(uint64_t va, uint64_t bytes) {
        if (bytes == 0 || ((va | bytes) & kPageMask) != 0) {
            return false;
        }
        uint32_t pos = 0;
        while (pos < count_ && spans_[pos].base < va) {
            pos++;
        }
        // Reject overlap with existing free spans
        if (pos > 0 && spans_[pos - 1].base + spans_[pos - 1].len > va) {
            return false;
        }
        if (pos < count_ && va + bytes > spans_[pos].base) {
            return false;
        }

        const bool mergePrev = (pos > 0 && spans_[pos - 1].base + spans_[pos - 1].len == va);
        const bool mergeNext = (pos < count_ && va + bytes == spans_[pos].base);

        if (mergePrev && mergeNext) {
            spans_[pos - 1].len += bytes + spans_[pos].len;
            for (uint32_t j = pos; j + 1 < count_; ++j) {
                spans_[j] = spans_[j + 1];
            }
            count_--;
        } else if (mergePrev) {
            spans_[pos - 1].len += bytes;
        } else if (mergeNext) {
            spans_[pos].base = va;
            spans_[pos].len += bytes;
        } else {
            if (count_ >= kMaxFreeSpans) {
                return false;
            }
            for (uint32_t j = count_; j > pos; --j) {
                spans_[j] = spans_[j - 1];
            }
            spans_[pos] = Span{va, bytes};
            count_++;
        }
        if (allocatedBytes_ >= bytes) {
            allocatedBytes_ -= bytes;
        }
        return true;
    }

    uint32_t freeSpanCount() const { return count_; }
    uint64_t allocatedBytes() const { return allocatedBytes_; }

private:
    static constexpr uint64_t alignUp(uint64_t v, uint64_t a) {
        return (v + a - 1ULL) & ~(a - 1ULL);
    }

    Span     spans_[kMaxFreeSpans]{};
    uint32_t count_          = 0;
    uint64_t allocatedBytes_ = 0;
};

} // namespace a830::smmu
