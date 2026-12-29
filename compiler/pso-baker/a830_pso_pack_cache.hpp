// SPDX-License-Identifier: MIT
//
// a830_pso_pack_cache.hpp -- Seatbelt-sandbox-safe, zero-mmap, multi-process
// flock() flat-pack cache & pre-baked PSO serializer for A830Direct (Adreno 830v2).
//
// Design invariants:
//   - Compatible with Apple Seatbelt `com.apple.metal/<tag>/functions0.(data|list)`.
//   - ZERO mmap (avoids sandbox cross-process mmap denials & SIGBUS on truncation).
//   - Crash-safe append-only pread/pwrite with IEEE CRC-32 + SHA-256 verification.
//   - Enforces Adreno 830v2 hardware errata (`validateA830PsoHeader`, including
//     the 32768 degenerate triangle `kDgenRastLines` rule) on BOTH store and load!
//   - Zero Objective-C / Foundation / LLVM dependencies; compiles cleanly on Linux & arm64e.
#pragma once

#include "pm4_a830.hpp"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <pthread.h>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace a830::baker {

// =========================================================================
// 1. Minimal Little-Endian Codecs, IEEE CRC-32, and Self-Contained SHA-256
// =========================================================================
inline void putLe32(uint8_t *p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

inline void putLe64(uint8_t *p, uint64_t v) noexcept {
    for (int i = 0; i < 8; ++i) {
        p[i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
    }
}

inline uint32_t getLe32(const uint8_t *p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t getLe64(const uint8_t *p) noexcept {
    uint64_t v = 0ULL;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(p[i]) << (i * 8);
    }
    return v;
}

namespace detail {
constexpr std::array<uint32_t, 256> makeCrc32Table() noexcept {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256u; ++i) {
        uint32_t c = i;
        for (int b = 0; b < 8; ++b) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        t[i] = c;
    }
    return t;
}
inline constexpr std::array<uint32_t, 256> kCrc32Table = makeCrc32Table();

inline constexpr uint32_t rotr32(uint32_t x, uint32_t n) noexcept {
    return (x >> n) | (x << (32u - n));
}

inline constexpr uint32_t kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};
} // namespace detail

inline uint32_t crc32Ieee(const uint8_t *data, size_t len) noexcept {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        c = detail::kCrc32Table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

using Key32 = std::array<uint8_t, 32>;

class Sha256 {
public:
    Sha256() noexcept { reset(); }

    void reset() noexcept {
        h_[0] = 0x6a09e667u; h_[1] = 0xbb67ae85u; h_[2] = 0x3c6ef372u; h_[3] = 0xa54ff53au;
        h_[4] = 0x510e527fu; h_[5] = 0x9b05688cu; h_[6] = 0x1f83d9abu; h_[7] = 0x5be0cd19u;
        totalBytes_ = 0ULL;
        bufLen_ = 0u;
    }

    void update(const void *data, size_t len) noexcept {
        if (!data || len == 0u) return;
        const auto *p = static_cast<const uint8_t *>(data);
        totalBytes_ += static_cast<uint64_t>(len);
        if (bufLen_ > 0u) {
            const size_t take = (64u - bufLen_ < len) ? (64u - bufLen_) : len;
            std::memcpy(buf_ + bufLen_, p, take);
            bufLen_ += take;
            p += take;
            len -= take;
            if (bufLen_ == 64u) {
                compress(buf_);
                bufLen_ = 0u;
            }
        }
        while (len >= 64u) {
            compress(p);
            p += 64u;
            len -= 64u;
        }
        if (len > 0u) {
            std::memcpy(buf_, p, len);
            bufLen_ = len;
        }
    }

    Key32 finish() noexcept {
        const uint64_t bitLen = totalBytes_ * 8ULL;
        uint8_t pad[64]{};
        pad[0] = 0x80u;
        const size_t padLen = (bufLen_ < 56u) ? (56u - bufLen_) : (120u - bufLen_);
        update(pad, padLen);
        uint8_t lenBe[8];
        for (int i = 0; i < 8; ++i) {
            lenBe[i] = static_cast<uint8_t>((bitLen >> ((7 - i) * 8)) & 0xFFu);
        }
        update(lenBe, 8u);
        Key32 out{};
        for (int i = 0; i < 8; ++i) {
            out[i * 4 + 0] = static_cast<uint8_t>((h_[i] >> 24) & 0xFFu);
            out[i * 4 + 1] = static_cast<uint8_t>((h_[i] >> 16) & 0xFFu);
            out[i * 4 + 2] = static_cast<uint8_t>((h_[i] >> 8) & 0xFFu);
            out[i * 4 + 3] = static_cast<uint8_t>(h_[i] & 0xFFu);
        }
        return out;
    }

    static Key32 hash(const void *data, size_t len) noexcept {
        Sha256 s;
        s.update(data, len);
        return s.finish();
    }

private:
    void compress(const uint8_t block[64]) noexcept {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block[i * 4 + 0]) << 24) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(block[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = detail::rotr32(w[i - 15], 7) ^ detail::rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = detail::rotr32(w[i - 2], 17) ^ detail::rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3];
        uint32_t e = h_[4], f = h_[5], g = h_[6], h = h_[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t S1 = detail::rotr32(e, 6) ^ detail::rotr32(e, 11) ^ detail::rotr32(e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t t1 = h + S1 + ch + detail::kSha256K[i] + w[i];
            const uint32_t S0 = detail::rotr32(a, 2) ^ detail::rotr32(a, 13) ^ detail::rotr32(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t t2 = S0 + maj;
            h = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d;
        h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
    }

    uint32_t h_[8]{};
    uint64_t totalBytes_ = 0ULL;
    uint8_t  buf_[64]{};
    size_t   bufLen_ = 0u;
};

struct Key32Hash {
    size_t operator()(const Key32 &k) const noexcept {
        uint64_t h = 0ULL;
        std::memcpy(&h, k.data(), sizeof(h));
        return static_cast<size_t>(h);
    }
};

// =========================================================================
// 2. Pre-Baked A830v2 PSO Artifact Codec (Header + Static PM4 + Shader ISA)
// =========================================================================
inline constexpr uint32_t kBakerAbiVersion = 1u;

struct BakedPsoArtifact {
    pm4::PrebakedPsoHeader header{};
    std::vector<uint32_t>  pm4Words;  // Pre-baked Gen8 static register block
    std::vector<uint8_t>   isaBytes;  // Compiled A830 ir3 shader machine code
};

// Compute deterministic 32-byte cache key binding shader IR + pipeline state + A830v2 chip ID.
inline Key32 computePsoCacheKey(const void *irBytes,
                                size_t irLen,
                                const void *stateDesc,
                                size_t stateLen) noexcept {
    Sha256 h;
    uint8_t tag[8];
    putLe32(tag + 0, pm4::kChipIdA830v2);
    putLe32(tag + 4, kBakerAbiVersion);
    h.update(tag, sizeof(tag));
    h.update(irBytes, irLen);
    h.update(stateDesc, stateLen);
    return h.finish();
}

// Serialize & strictly validate a BakedPsoArtifact before writing to disk.
inline bool serializeBakedPso(const BakedPsoArtifact &art, std::vector<uint8_t> &out) {
    if (!pm4::validateA830PsoHeader(art.header)) {
        return false;
    }
    if (art.pm4Words.size() != art.header.pm4Dwords || art.pm4Words.empty() || art.isaBytes.empty()) {
        return false;
    }
    const uint32_t pm4Bytes = static_cast<uint32_t>(art.pm4Words.size() * 4u);
    const uint32_t isaBytes = static_cast<uint32_t>(art.isaBytes.size());
    out.resize(sizeof(pm4::PrebakedPsoHeader) + 8u + pm4Bytes + isaBytes);

    uint8_t *p = out.data();
    // Runtime IOVAs are zeroed on disk (filled when uploaded into process TTBR0)
    pm4::PrebakedPsoHeader diskHdr = art.header;
    diskHdr.shaderIsaIova = 0ULL;
    diskHdr.pm4BlockIova  = 0ULL;
    std::memcpy(p, &diskHdr, sizeof(diskHdr));
    p += sizeof(diskHdr);

    putLe32(p + 0, pm4Bytes);
    putLe32(p + 4, isaBytes);
    p += 8u;

    for (uint32_t w : art.pm4Words) {
        putLe32(p, w);
        p += 4u;
    }
    std::memcpy(p, art.isaBytes.data(), isaBytes);
    return true;
}

inline bool deserializeBakedPso(const uint8_t *data, size_t len, BakedPsoArtifact &out) {
    if (!data || len < sizeof(pm4::PrebakedPsoHeader) + 8u) {
        return false;
    }
    pm4::PrebakedPsoHeader hdr{};
    std::memcpy(&hdr, data, sizeof(hdr));
    if (!pm4::validateA830PsoHeader(hdr)) {
        return false;
    }
    const uint32_t pm4Bytes = getLe32(data + sizeof(hdr));
    const uint32_t isaBytes = getLe32(data + sizeof(hdr) + 4u);
    if (pm4Bytes != hdr.pm4Dwords * 4u || isaBytes == 0u) {
        return false;
    }
    if (len != sizeof(hdr) + 8u + pm4Bytes + isaBytes) {
        return false;
    }
    out.header = hdr;
    out.pm4Words.resize(hdr.pm4Dwords);
    const uint8_t *p = data + sizeof(hdr) + 8u;
    for (uint32_t i = 0; i < hdr.pm4Dwords; ++i) {
        out.pm4Words[i] = getLe32(p + i * 4u);
    }
    out.isaBytes.assign(p + pm4Bytes, p + pm4Bytes + isaBytes);
    return true;
}

// =========================================================================
// 3. Sandbox-Safe Zero-mmap Multi-Process Flat-Pack Store
//    Files: <dir>/<stem>.data + <dir>/<stem>.list (e.g. stem="functions0")
// =========================================================================
enum class PackStatus {
    Stored         = 0,
    AlreadyPresent = 1,
    CapExceeded    = 2,
    ReadOnly       = 3,
    InvalidPso     = 4,
    IoError        = -1,
};

class A830PsoPackStore {
public:
    static constexpr uint8_t  kDataMagic[8]     = {'A', '8', '3', '0', 'P', 'S', 'O', '1'};
    static constexpr uint8_t  kRecMagic[4]      = {'A', '8', 'P', 'S'};
    static constexpr uint32_t kDataHeaderBytes  = 16u;
    static constexpr uint32_t kRecHeaderBytes   = 72u; // 4 magic + 4 len + 32 key + 32 sha256
    static constexpr uint32_t kListEntryBytes   = 48u; // 32 key + 8 off + 4 len + 4 crc32
    static constexpr uint64_t kDefaultMaxBytes  = 64ULL * 1024ULL * 1024ULL;
    static constexpr uint32_t kMaxPayloadBytes  = 16u * 1024u * 1024u;

    A830PsoPackStore(std::string dir,
                     std::string stem = "functions0",
                     bool readOnly = false,
                     uint64_t maxDataBytes = kDefaultMaxBytes)
        : dir_(std::move(dir)),
          dataPath_(dir_ + "/" + stem + ".data"),
          listPath_(dir_ + "/" + stem + ".list"),
          readOnly_(readOnly),
          maxDataBytes_(maxDataBytes) {
        pthread_mutex_init(&mu_, nullptr);
    }

    ~A830PsoPackStore() {
        if (dataFd_ >= 0) ::close(dataFd_);
        if (listFd_ >= 0) ::close(listFd_);
        pthread_mutex_destroy(&mu_);
    }

    A830PsoPackStore(const A830PsoPackStore &) = delete;
    A830PsoPackStore &operator=(const A830PsoPackStore &) = delete;

    const std::string &dataPath() const noexcept { return dataPath_; }
    const std::string &listPath() const noexcept { return listPath_; }

    size_t indexedCount() {
        pthread_mutex_lock(&mu_);
        const size_t n = index_.size();
        pthread_mutex_unlock(&mu_);
        return n;
    }

    // Store a validated A830v2 pre-baked PSO artifact (flock-serialized, zero mmap).
    PackStatus storePso(const Key32 &key, const BakedPsoArtifact &art) {
        if (readOnly_) return PackStatus::ReadOnly;
        std::vector<uint8_t> payload;
        if (!serializeBakedPso(art, payload)) {
            return PackStatus::InvalidPso;
        }
        return storeRaw(key, payload.data(), payload.size());
    }

    // Load & integrity-verify a pre-baked A830v2 PSO artifact (zero mmap, crash-safe pread).
    bool loadPso(const Key32 &key, BakedPsoArtifact &out) {
        std::vector<uint8_t> payload;
        if (!loadRaw(key, payload)) {
            return false;
        }
        return deserializeBakedPso(payload.data(), payload.size(), out);
    }

    PackStatus storeRaw(const Key32 &key, const uint8_t *payload, size_t len) {
        if (readOnly_) return PackStatus::ReadOnly;
        if (!payload || len == 0u || len > kMaxPayloadBytes) return PackStatus::IoError;
        pthread_mutex_lock(&mu_);
        const PackStatus st = storeLocked(key, payload, len);
        pthread_mutex_unlock(&mu_);
        return st;
    }

    bool loadRaw(const Key32 &key, std::vector<uint8_t> &out) {
        pthread_mutex_lock(&mu_);
        const bool ok = loadLocked(key, out);
        pthread_mutex_unlock(&mu_);
        return ok;
    }

private:
    struct IndexEntry {
        uint64_t offset = 0ULL;
        uint32_t length = 0u;
    };

    struct FlockGuard {
        int fd = -1;
        bool locked = false;
        FlockGuard(int f, int op) : fd(f) {
            if (fd >= 0) {
                while (::flock(fd, op) != 0) {
                    if (errno != EINTR) return;
                }
                locked = true;
            }
        }
        ~FlockGuard() {
            if (locked && fd >= 0) {
                while (::flock(fd, LOCK_UN) != 0 && errno == EINTR) {}
            }
        }
    };

    static bool preadAll(int fd, uint8_t *buf, size_t n, off_t off) noexcept {
        size_t got = 0u;
        while (got < n) {
            const ssize_t r = ::pread(fd, buf + got, n - got, off + static_cast<off_t>(got));
            if (r < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (r == 0) return false;
            got += static_cast<size_t>(r);
        }
        return true;
    }

    static bool pwriteAll(int fd, const uint8_t *buf, size_t n, off_t off) noexcept {
        size_t put = 0u;
        while (put < n) {
            const ssize_t w = ::pwrite(fd, buf + put, n - put, off + static_cast<off_t>(put));
            if (w < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            put += static_cast<size_t>(w);
        }
        return true;
    }

    bool ensureOpenLocked(bool wantWrite) {
        if (wantWrite && readOnly_) return false;
        if (dataFd_ >= 0 && listFd_ >= 0 && (!wantWrite || fdsWritable_)) {
            return true;
        }
        if (dataFd_ >= 0) { ::close(dataFd_); dataFd_ = -1; }
        if (listFd_ >= 0) { ::close(listFd_); listFd_ = -1; }
        fdsWritable_ = false;
        const int flags = wantWrite ? (O_RDWR | O_CREAT) : O_RDONLY;
        dataFd_ = ::open(dataPath_.c_str(), flags | O_CLOEXEC, 0644);
        if (dataFd_ < 0) return false;
        listFd_ = ::open(listPath_.c_str(), flags | O_CLOEXEC, 0644);
        if (listFd_ < 0) {
            ::close(dataFd_);
            dataFd_ = -1;
            return false;
        }
        fdsWritable_ = wantWrite;
        return true;
    }

    bool ensureDataHeaderLocked() {
        struct stat st{};
        if (::fstat(dataFd_, &st) != 0) return false;
        if (st.st_size == 0) {
            uint8_t hdr[kDataHeaderBytes]{};
            std::memcpy(hdr, kDataMagic, 8u);
            putLe32(hdr + 8u, kBakerAbiVersion);
            putLe32(hdr + 12u, pm4::kChipIdA830v2);
            return pwriteAll(dataFd_, hdr, sizeof(hdr), 0);
        }
        if (static_cast<uint64_t>(st.st_size) < kDataHeaderBytes) return false;
        uint8_t hdr[kDataHeaderBytes]{};
        if (!preadAll(dataFd_, hdr, sizeof(hdr), 0)) return false;
        return std::memcmp(hdr, kDataMagic, 8u) == 0 &&
               getLe32(hdr + 8u) == kBakerAbiVersion &&
               getLe32(hdr + 12u) == pm4::kChipIdA830v2;
    }

    // Incrementally load any new 48-byte list entries written by sibling processes.
    // Ignores any partial/torn trailing bytes left by a killed writer.
    void refreshIndexLocked() {
        struct stat st{};
        if (listFd_ < 0 || ::fstat(listFd_, &st) != 0) return;
        const uint64_t fileSz = static_cast<uint64_t>(st.st_size);
        const uint64_t usable = (fileSz / kListEntryBytes) * kListEntryBytes;
        if (usable <= listReadPos_) return;

        std::vector<uint8_t> buf(static_cast<size_t>(usable - listReadPos_));
        if (!preadAll(listFd_, buf.data(), buf.size(), static_cast<off_t>(listReadPos_))) {
            return;
        }
        for (size_t off = 0u; off + kListEntryBytes <= buf.size(); off += kListEntryBytes) {
            const uint8_t *e = buf.data() + off;
            const uint32_t storedCrc = getLe32(e + 44u);
            if (crc32Ieee(e, 44u) != storedCrc) {
                continue; // Corrupted entry skipped safely
            }
            Key32 k{};
            std::memcpy(k.data(), e, 32u);
            const uint64_t recOff = getLe64(e + 32u);
            const uint32_t recLen = getLe32(e + 40u);
            if (recOff >= kDataHeaderBytes && recLen > 0u && recLen <= kMaxPayloadBytes) {
                index_[k] = IndexEntry{recOff, recLen};
            }
        }
        listReadPos_ = usable;
    }

    bool loadLocked(const Key32 &key, std::vector<uint8_t> &out) {
        if (!ensureOpenLocked(false)) return false;
        FlockGuard lk(listFd_, LOCK_SH);
        if (!lk.locked) return false;
        refreshIndexLocked();

        auto it = index_.find(key);
        if (it == index_.end()) return false;

        uint8_t recHdr[kRecHeaderBytes];
        if (!preadAll(dataFd_, recHdr, sizeof(recHdr), static_cast<off_t>(it->second.offset))) {
            return false;
        }
        if (std::memcmp(recHdr, kRecMagic, 4u) != 0) return false;
        const uint32_t payLen = getLe32(recHdr + 4u);
        if (payLen != it->second.length || payLen > kMaxPayloadBytes) return false;
        if (std::memcmp(recHdr + 8u, key.data(), 32u) != 0) return false;

        out.resize(payLen);
        if (!preadAll(dataFd_, out.data(), payLen,
                      static_cast<off_t>(it->second.offset + kRecHeaderBytes))) {
            out.clear();
            return false;
        }
        const Key32 actualSha = Sha256::hash(out.data(), out.size());
        if (std::memcmp(actualSha.data(), recHdr + 40u, 32u) != 0) {
            out.clear();
            return false;
        }
        return true;
    }

    PackStatus storeLocked(const Key32 &key, const uint8_t *payload, size_t len) {
        if (!ensureOpenLocked(true)) return PackStatus::IoError;
        FlockGuard lk(listFd_, LOCK_EX);
        if (!lk.locked) return PackStatus::IoError;
        if (!ensureDataHeaderLocked()) return PackStatus::IoError;
        refreshIndexLocked();

        if (index_.find(key) != index_.end()) {
            return PackStatus::AlreadyPresent;
        }

        struct stat dst{};
        if (::fstat(dataFd_, &dst) != 0) return PackStatus::IoError;
        const uint64_t writeOff = static_cast<uint64_t>(dst.st_size);
        const uint64_t recTotal = kRecHeaderBytes + static_cast<uint64_t>(len);
        if (writeOff + recTotal > maxDataBytes_) {
            return PackStatus::CapExceeded;
        }

        // Write full data record BEFORE appending the index entry (crash-safe commit order!)
        const Key32 sha = Sha256::hash(payload, len);
        uint8_t recHdr[kRecHeaderBytes]{};
        std::memcpy(recHdr, kRecMagic, 4u);
        putLe32(recHdr + 4u, static_cast<uint32_t>(len));
        std::memcpy(recHdr + 8u, key.data(), 32u);
        std::memcpy(recHdr + 40u, sha.data(), 32u);

        if (!pwriteAll(dataFd_, recHdr, sizeof(recHdr), static_cast<off_t>(writeOff)) ||
            !pwriteAll(dataFd_, payload, len, static_cast<off_t>(writeOff + kRecHeaderBytes))) {
            return PackStatus::IoError;
        }

        struct stat lst{};
        if (::fstat(listFd_, &lst) != 0) return PackStatus::IoError;
        const uint64_t listOff = (static_cast<uint64_t>(lst.st_size) / kListEntryBytes) * kListEntryBytes;

        uint8_t entry[kListEntryBytes]{};
        std::memcpy(entry, key.data(), 32u);
        putLe64(entry + 32u, writeOff);
        putLe32(entry + 40u, static_cast<uint32_t>(len));
        putLe32(entry + 44u, crc32Ieee(entry, 44u));

        if (!pwriteAll(listFd_, entry, sizeof(entry), static_cast<off_t>(listOff))) {
            return PackStatus::IoError;
        }
        index_[key] = IndexEntry{writeOff, static_cast<uint32_t>(len)};
        listReadPos_ = listOff + kListEntryBytes;
        return PackStatus::Stored;
    }

    std::string dir_;
    std::string dataPath_;
    std::string listPath_;
    bool        readOnly_     = false;
    uint64_t    maxDataBytes_ = kDefaultMaxBytes;
    int         dataFd_       = -1;
    int         listFd_       = -1;
    bool        fdsWritable_  = false;
    uint64_t    listReadPos_  = 0ULL;
    pthread_mutex_t mu_{};
    std::unordered_map<Key32, IndexEntry, Key32Hash> index_;
};

// =========================================================================
// 4. Two-Level PSO Baker Session (Hot RAM L1 + Persistent Seatbelt L2)
// =========================================================================
struct BakerStats {
    uint64_t l1Hits   = 0ULL;
    uint64_t l2Hits   = 0ULL;
    uint64_t compiles = 0ULL;
};

class PsoBakerSession {
public:
    explicit PsoBakerSession(A830PsoPackStore &store) : store_(store) {}

    // Lookup in L1 -> L2 -> invoke `bakeFn(BakedPsoArtifact&)` only on cold miss!
    template <typename BakeFn>
    bool getOrBake(const Key32 &key, BakedPsoArtifact &out, BakeFn &&bakeFn) {
        auto it = l1_.find(key);
        if (it != l1_.end()) {
            out = it->second;
            stats_.l1Hits++;
            return true;
        }
        if (store_.loadPso(key, out)) {
            l1_[key] = out;
            stats_.l2Hits++;
            return true;
        }
        BakedPsoArtifact fresh{};
        if (!bakeFn(fresh) || !pm4::validateA830PsoHeader(fresh.header)) {
            return false;
        }
        stats_.compiles++;
        (void)store_.storePso(key, fresh);
        l1_[key] = fresh;
        out = std::move(fresh);
        return true;
    }

    void clearL1() { l1_.clear(); }
    const BakerStats &stats() const noexcept { return stats_; }

private:
    A830PsoPackStore &store_;
    std::unordered_map<Key32, BakedPsoArtifact, Key32Hash> l1_;
    BakerStats stats_{};
};

} // namespace a830::baker
