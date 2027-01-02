// SPDX-License-Identifier: MIT
//
// test_a830_func_constants.cpp -- Host Linux ASan/UBSan tests for
// a830_func_constants.hpp (MTLDataType -> A830AirFuncConstValue mapping,
// SIMD3 range stride, name-vs-index precedence, and non-UTF8 diag sanitization).

#include "a830_func_constants.hpp"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>

int main() {
    // 1. Exhaustive MTLDataType -> A830AirFuncConstType + packed size + SIMD3 stride checks
    {
        struct Case {
            uint64_t mtlType;
            uint32_t expectedBase;
            uint32_t expectedComps;
            uint32_t expectedPacked;
            uint32_t expectedStride;
        };
        const Case cases[] = {
            { 3u,   A830_AIR_FC_FLOAT,  1u, 4u,  4u  },
            { 4u,   A830_AIR_FC_FLOAT,  2u, 8u,  8u  },
            { 5u,   A830_AIR_FC_FLOAT,  3u, 12u, 16u }, // simd_float3 stride 16B, packed 12B
            { 6u,   A830_AIR_FC_FLOAT,  4u, 16u, 16u },
            { 16u,  A830_AIR_FC_HALF,   1u, 2u,  2u  },
            { 18u,  A830_AIR_FC_HALF,   3u, 6u,  8u  }, // simd_half3 stride 8B, packed 6B
            { 29u,  A830_AIR_FC_INT32,  1u, 4u,  4u  },
            { 33u,  A830_AIR_FC_UINT32, 1u, 4u,  4u  },
            { 36u,  A830_AIR_FC_UINT32, 4u, 16u, 16u },
            { 37u,  A830_AIR_FC_INT16,  1u, 2u,  2u  },
            { 41u,  A830_AIR_FC_UINT16, 1u, 2u,  2u  },
            { 45u,  A830_AIR_FC_INT8,   1u, 1u,  1u  },
            { 49u,  A830_AIR_FC_UINT8,  1u, 1u,  1u  },
            { 53u,  A830_AIR_FC_BOOL,   1u, 1u,  1u  },
            { 55u,  A830_AIR_FC_BOOL,   3u, 3u,  4u  }, // simd_bool3 stride 4B, packed 3B
            { 81u,  A830_AIR_FC_INT64,  1u, 8u,  8u  },
            { 83u,  A830_AIR_FC_INT64,  3u, 24u, 32u }, // simd_long3 stride 32B, packed 24B
            { 88u,  A830_AIR_FC_UINT64, 4u, 32u, 32u },
            { 121u, A830_AIR_FC_BFLOAT, 1u, 2u,  2u  },
            { 123u, A830_AIR_FC_BFLOAT, 3u, 6u,  8u  },
            { 124u, A830_AIR_FC_BFLOAT, 4u, 8u,  8u  },
        };
        for (const auto &c : cases) {
            uint32_t nmType = 0u, packed = 0u, stride = 0u;
            assert(a830::mtlDataTypeToNmAirFc(c.mtlType, &nmType, &packed, &stride));
            assert(A830_AIR_FC_TYPE_BASE(nmType) == c.expectedBase);
            assert(A830_AIR_FC_TYPE_COMPONENTS(nmType) == c.expectedComps);
            assert(packed == c.expectedPacked);
            assert(stride == c.expectedStride);
        }
        // Unsupported / non-FC MTLDataType values rejected cleanly
        uint32_t t = 0u, p = 0u, s = 0u;
        assert(!a830::mtlDataTypeToNmAirFc(0u, &t, &p, &s));   // None
        assert(!a830::mtlDataTypeToNmAirFc(1u, &t, &p, &s));   // Struct
        assert(!a830::mtlDataTypeToNmAirFc(15u, &t, &p, &s));  // Float4x4
        assert(!a830::mtlDataTypeToNmAirFc(58u, &t, &p, &s));  // Texture
    }

    // 2. Named vs indexed resolution + index precedence + deterministic sorting
    {
        a830::A830FuncConstMap m;
        assert(m.empty());
        const uint32_t vNamed = 9u;
        const uint32_t vIndex = 7u;
        const float vFloat = 1.25f;
        const uint8_t vBool = 1u;
        assert(m.setByName(&vNamed, 33u /* UInt */, "k"));
        assert(m.setByName(&vFloat, 3u /* Float */, "f"));
        assert(m.setByName(&vBool, 53u /* Bool */, "unused_const"));
        // Index binding overrides named binding at same index 3 (Metal spec)
        assert(m.setByIndex(&vIndex, 33u /* UInt */, 3u));
        assert(m.setByIndex(&vBool, 53u /* Bool */, 1u));

        std::unordered_map<std::string, uint32_t> decl = {
            { "k", 3u },
            { "f", 7u },
        };
        std::vector<A830AirFuncConstValue> resolved;
        m.resolve(decl, resolved);
        assert(resolved.size() == 3u);
        assert(resolved[0].index == 1u && resolved[0].size == 1u && resolved[0].data[0] == 1u);
        assert(resolved[1].index == 3u && resolved[1].size == 4u);
        uint32_t gotK = 0u;
        std::memcpy(&gotK, resolved[1].data, 4u);
        assert(gotK == 7u); // index won over name=9!
        assert(resolved[2].index == 7u && resolved[2].size == 4u);
        float gotF = 0.0f;
        std::memcpy(&gotF, resolved[2].data, 4u);
        assert(std::fabs(gotF - 1.25f) < 1e-6f);

        // Reset clears both maps
        m.reset();
        assert(m.empty());
        m.resolve(decl, resolved);
        assert(resolved.empty());
    }

    // 3. setRange with SIMD3 16B stride -> 12B packed payload
    {
        a830::A830FuncConstMap m;
        alignas(16) float arr[2][4] = {
            { 1.0f, 2.0f, 3.0f, 999.0f },
            { 4.0f, 5.0f, 6.0f, 888.0f },
        };
        assert(m.setRange(arr, 5u /* Float3 */, 10u, 2u));
        std::vector<A830AirFuncConstValue> resolved;
        m.resolve({}, resolved);
        assert(resolved.size() == 2u);
        assert(resolved[0].index == 10u && resolved[0].size == 12u);
        assert(resolved[1].index == 11u && resolved[1].size == 12u);
        float out0[3]{}, out1[3]{};
        std::memcpy(out0, resolved[0].data, 12u);
        std::memcpy(out1, resolved[1].data, 12u);
        assert(out0[0] == 1.0f && out0[1] == 2.0f && out0[2] == 3.0f);
        assert(out1[0] == 4.0f && out1[1] == 5.0f && out1[2] == 6.0f);
        // Trailing bytes beyond packed size must remain zero-canonical
        for (size_t i = 12u; i < sizeof(resolved[0].data); ++i) {
            assert(resolved[0].data[i] == 0u);
            assert(resolved[1].data[i] == 0u);
        }
    }

    // 4. Non-UTF8 / control byte sanitization never produces empty/broken output
    {
        const char badUtf8[] = "err:\xff\xfe\x80\nbad\tmsg";
        char out[64]{};
        const size_t n = a830::sanitizeDiagText(badUtf8, out, sizeof(out));
        assert(n > 0u);
        assert(std::strcmp(out, "err:\\xff\\xfe\\x80 bad msg") == 0);
        // Null source handled cleanly
        assert(a830::sanitizeDiagText(nullptr, out, sizeof(out)) == 0u);
        assert(out[0] == '\0');
    }

    std::printf("test_a830_func_constants: ALL PASSED!\n");
    return 0;
}
