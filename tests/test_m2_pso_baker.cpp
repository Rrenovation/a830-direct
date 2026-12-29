// SPDX-License-Identifier: MIT
//
// test_m2_pso_baker.cpp -- Host ASan/UBSan verification of Seatbelt-safe
// zero-mmap A830PsoPackStore & PsoBakerSession.
#include "a830_pso_pack_cache.hpp"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

using namespace a830::pm4;
using namespace a830::baker;

static BakedPsoArtifact makeSamplePso(uint32_t seed, bool fbFetch = false) {
    BakedPsoArtifact a{};
    a.header.magic        = kPrebakedPsoMagic;
    a.header.chipId       = kChipIdA830v2;
    a.header.pm4Dwords    = 8u;
    a.header.flags        = kPsoFlagTrianglePipeline | (fbFetch ? kPsoFlagUsesFbFetch : 0u);
    a.header.dgenRastMode = kDgenRastLines;
    a.pm4Words.resize(8u);
    for (uint32_t i = 0; i < 8u; ++i) {
        a.pm4Words[i] = 0x40000000u ^ (seed + i * 17u);
    }
    a.isaBytes.resize(64u);
    for (uint32_t i = 0; i < 64u; ++i) {
        a.isaBytes[i] = static_cast<uint8_t>((seed * 3u + i) & 0xFFu);
    }
    return a;
}

static void test_sha256_vector() {
    const Key32 dig = Sha256::hash("abc", 3u);
    // Expected SHA-256("abc"): ba7816bf 8f01cfea ...
    CHECK(dig[0] == 0xBAu && dig[1] == 0x78u && dig[2] == 0x16u && dig[3] == 0xBFu);
    CHECK(dig[31] == 0xADu);
    printf("  [PASS] test_sha256_vector\n");
}

static void test_pack_store_cross_process_and_crash_safety() {
    char tmpl[] = "/tmp/a830_pso_cache_XXXXXX";
    char *dir = ::mkdtemp(tmpl);
    CHECK(dir != nullptr);

    const char *irA = "air_shader_v1_quad";
    const char *stA = "bgra8_blend_over";
    const Key32 keyA = computePsoCacheKey(irA, strlen(irA), stA, strlen(stA));
    const Key32 keyB = computePsoCacheKey("air_shader_v2_blur", 18u, "ubwc5_fbfetch", 13u);

    // 1. Writer process A stores a valid PSO and fails-fast on a broken A830 erratum PSO
    {
        A830PsoPackStore writer(dir, "functions0");
        BakedPsoArtifact bad = makeSamplePso(1u);
        bad.header.dgenRastMode = kDgenRastTriangles; // Missing A830 32768 quirk!
        CHECK(writer.storePso(keyA, bad) == PackStatus::InvalidPso);

        BakedPsoArtifact goodA = makeSamplePso(42u, false);
        CHECK(writer.storePso(keyA, goodA) == PackStatus::Stored);
        CHECK(writer.storePso(keyA, goodA) == PackStatus::AlreadyPresent);
    }

    // 2. Simulate crash leaving 17 torn bytes at the end of functions0.list
    {
        const std::string listPath = std::string(dir) + "/functions0.list";
        int fd = ::open(listPath.c_str(), O_WRONLY | O_APPEND);
        CHECK(fd >= 0);
        uint8_t garbage[17];
        memset(garbage, 0xEE, sizeof(garbage));
        CHECK(::write(fd, garbage, sizeof(garbage)) == 17);
        ::close(fd);
    }

    // 3. Reader/sibling process B opens same Seatbelt pack without mmap, reads keyA cleanly,
    //    and appends keyB cleanly over the torn tail!
    {
        A830PsoPackStore sibling(dir, "functions0");
        BakedPsoArtifact loaded{};
        CHECK(sibling.loadPso(keyA, loaded));
        CHECK(loaded.header.pm4Dwords == 8u);
        CHECK(loaded.pm4Words[0] == (0x40000000u ^ 42u));
        CHECK(loaded.isaBytes.size() == 64u && loaded.isaBytes[0] == static_cast<uint8_t>(42u * 3u));

        // Append keyB
        BakedPsoArtifact goodB = makeSamplePso(99u, true);
        CHECK(sibling.storePso(keyB, goodB) == PackStatus::Stored);
    }

    // 4. Warm restart via PsoBakerSession: L2 hit -> 0 shader compiles!
    {
        A830PsoPackStore roStore(dir, "functions0", /*readOnly=*/true);
        PsoBakerSession sess(roStore);
        BakedPsoArtifact out{};
        bool bakeCalled = false;
        CHECK(sess.getOrBake(keyB, out, [&](BakedPsoArtifact &) {
            bakeCalled = true;
            return false;
        }));
        CHECK(!bakeCalled);
        CHECK(sess.stats().l2Hits == 1ULL && sess.stats().compiles == 0ULL);
        CHECK((out.header.flags & kPsoFlagUsesFbFetch) != 0u);

        // Second lookup hits L1 RAM
        CHECK(sess.getOrBake(keyB, out, [&](BakedPsoArtifact &) { return false; }));
        CHECK(sess.stats().l1Hits == 1ULL && sess.stats().l2Hits == 1ULL);
    }

    // 5. Corrupt 1 byte inside functions0.data payload -> SHA-256 must reject!
    {
        const std::string dataPath = std::string(dir) + "/functions0.data";
        int fd = ::open(dataPath.c_str(), O_RDWR);
        CHECK(fd >= 0);
        uint8_t b = 0u;
        const off_t flipOff = static_cast<off_t>(A830PsoPackStore::kDataHeaderBytes +
                                                 A830PsoPackStore::kRecHeaderBytes + 4u);
        CHECK(::pread(fd, &b, 1u, flipOff) == 1);
        b ^= 0x55u;
        CHECK(::pwrite(fd, &b, 1u, flipOff) == 1);
        ::close(fd);

        A830PsoPackStore checker(dir, "functions0", true);
        BakedPsoArtifact out{};
        CHECK(!checker.loadPso(keyA, out)); // Tampered payload rejected!
        CHECK(checker.loadPso(keyB, out));  // Untouched sibling record still valid!
    }

    // Clean up temp directory
    ::unlink((std::string(dir) + "/functions0.data").c_str());
    ::unlink((std::string(dir) + "/functions0.list").c_str());
    ::rmdir(dir);

    printf("  [PASS] test_pack_store_cross_process_and_crash_safety\n");
}

int main() {
    printf("Running M2 Sandbox-Safe PSO Baker Cache tests...\n");
    test_sha256_vector();
    test_pack_store_cross_process_and_crash_safety();
    printf("ALL M2 PSO BAKER CACHE TESTS PASSED!\n");
    return 0;
}
