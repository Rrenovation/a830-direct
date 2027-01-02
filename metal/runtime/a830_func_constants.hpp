// SPDX-License-Identifier: MIT
//
// a830_func_constants.hpp -- Pure C++20 Metal MTLFunctionConstantValues ->
// A830AirFuncConstValue mapping, resolution, and safe diagnostic sanitization.
//
// Header-only so both iOS arm64e A830DirectMetal.mm and Host Linux ASan/UBSan
// unit tests exercise the exact same implementation.

#ifndef A830_FUNC_CONSTANTS_HPP
#define A830_FUNC_CONSTANTS_HPP

#include "air_to_nir/air_to_nir_cabi.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace a830 {

// Map Apple Metal MTLDataType raw enum value to A830AirFuncConstType + vector width,
// packed byte size (matching nm_air load_func_constant / air_cache), and <simd/simd.h>
// array stride (for -[MTLFunctionConstantValues setConstantValues:type:withRange:]).
inline bool mtlDataTypeToNmAirFc(uint64_t mtlDataType,
                                 uint32_t *outNmType,
                                 uint32_t *outPackedSize,
                                 uint32_t *outSimdStride) {
    uint32_t base = 0u;
    uint32_t comps = 1u;
    uint32_t elemBytes = 0u;

    switch (mtlDataType) {
        // MTLDataTypeFloat .. Float4 = 3..6
        case 3u: case 4u: case 5u: case 6u:
            base = A830_AIR_FC_FLOAT; comps = static_cast<uint32_t>(mtlDataType - 2u); elemBytes = 4u; break;
        // MTLDataTypeHalf .. Half4 = 16..19
        case 16u: case 17u: case 18u: case 19u:
            base = A830_AIR_FC_HALF; comps = static_cast<uint32_t>(mtlDataType - 15u); elemBytes = 2u; break;
        // MTLDataTypeInt .. Int4 = 29..32
        case 29u: case 30u: case 31u: case 32u:
            base = A830_AIR_FC_INT32; comps = static_cast<uint32_t>(mtlDataType - 28u); elemBytes = 4u; break;
        // MTLDataTypeUInt .. UInt4 = 33..36
        case 33u: case 34u: case 35u: case 36u:
            base = A830_AIR_FC_UINT32; comps = static_cast<uint32_t>(mtlDataType - 32u); elemBytes = 4u; break;
        // MTLDataTypeShort .. Short4 = 37..40
        case 37u: case 38u: case 39u: case 40u:
            base = A830_AIR_FC_INT16; comps = static_cast<uint32_t>(mtlDataType - 36u); elemBytes = 2u; break;
        // MTLDataTypeUShort .. UShort4 = 41..44
        case 41u: case 42u: case 43u: case 44u:
            base = A830_AIR_FC_UINT16; comps = static_cast<uint32_t>(mtlDataType - 40u); elemBytes = 2u; break;
        // MTLDataTypeChar .. Char4 = 45..48
        case 45u: case 46u: case 47u: case 48u:
            base = A830_AIR_FC_INT8; comps = static_cast<uint32_t>(mtlDataType - 44u); elemBytes = 1u; break;
        // MTLDataTypeUChar .. UChar4 = 49..52
        case 49u: case 50u: case 51u: case 52u:
            base = A830_AIR_FC_UINT8; comps = static_cast<uint32_t>(mtlDataType - 48u); elemBytes = 1u; break;
        // MTLDataTypeBool .. Bool4 = 53..56
        case 53u: case 54u: case 55u: case 56u:
            base = A830_AIR_FC_BOOL; comps = static_cast<uint32_t>(mtlDataType - 52u); elemBytes = 1u; break;
        // MTLDataTypeLong .. Long4 = 81..84
        case 81u: case 82u: case 83u: case 84u:
            base = A830_AIR_FC_INT64; comps = static_cast<uint32_t>(mtlDataType - 80u); elemBytes = 8u; break;
        // MTLDataTypeULong .. ULong4 = 85..88
        case 85u: case 86u: case 87u: case 88u:
            base = A830_AIR_FC_UINT64; comps = static_cast<uint32_t>(mtlDataType - 84u); elemBytes = 8u; break;
        // MTLDataTypeBFloat .. BFloat4 = 121..124 (iOS 17+ / iOS 26)
        case 121u: case 122u: case 123u: case 124u:
            base = A830_AIR_FC_BFLOAT; comps = static_cast<uint32_t>(mtlDataType - 120u); elemBytes = 2u; break;
        default:
            return false;
    }

    const uint32_t packed = comps * elemBytes;
    const uint32_t stride = ((comps == 3u) ? 4u : comps) * elemBytes;
    if (packed == 0u || packed > sizeof(A830AirFuncConstValue::data)) {
        return false;
    }
    if (outNmType) *outNmType = A830_AIR_FC_MAKE_TYPE(base, comps);
    if (outPackedSize) *outPackedSize = packed;
    if (outSimdStride) *outSimdStride = stride;
    return true;
}

struct A830FuncConstMap {
    std::unordered_map<uint32_t, A830AirFuncConstValue> byIndex;
    std::unordered_map<std::string, A830AirFuncConstValue> byName;

    bool empty() const {
        return byIndex.empty() && byName.empty();
    }

    void reset() {
        byIndex.clear();
        byName.clear();
    }

    bool setByIndex(const void *value, uint64_t mtlDataType, uint32_t index) {
        if (!value) return false;
        uint32_t nmType = 0u, packed = 0u, stride = 0u;
        if (!mtlDataTypeToNmAirFc(mtlDataType, &nmType, &packed, &stride)) {
            return false;
        }
        A830AirFuncConstValue v{};
        v.index = index;
        v.type  = nmType;
        v.size  = packed;
        std::memcpy(v.data, value, packed);
        byIndex[index] = v;
        return true;
    }

    bool setRange(const void *values, uint64_t mtlDataType, uint32_t location, uint32_t length) {
        if (length == 0u) return true;
        if (!values) return false;
        uint32_t nmType = 0u, packed = 0u, stride = 0u;
        if (!mtlDataTypeToNmAirFc(mtlDataType, &nmType, &packed, &stride)) {
            return false;
        }
        const auto *bytes = static_cast<const uint8_t *>(values);
        for (uint32_t i = 0u; i < length; ++i) {
            A830AirFuncConstValue v{};
            v.index = location + i;
            v.type  = nmType;
            v.size  = packed;
            std::memcpy(v.data, bytes + static_cast<size_t>(i) * stride, packed);
            byIndex[v.index] = v;
        }
        return true;
    }

    bool setByName(const void *value, uint64_t mtlDataType, const char *name) {
        if (!value || !name || name[0] == '\0') return false;
        uint32_t nmType = 0u, packed = 0u, stride = 0u;
        if (!mtlDataTypeToNmAirFc(mtlDataType, &nmType, &packed, &stride)) {
            return false;
        }
        A830AirFuncConstValue v{};
        v.index = 0u;
        v.type  = nmType;
        v.size  = packed;
        std::memcpy(v.data, value, packed);
        byName[std::string(name)] = v;
        return true;
    }

    // Resolve named constants using function's declared name->index table, then
    // overlay indexed constants (Metal spec: indexed bindings take precedence
    // over named bindings at the same index), sorted deterministically by index.
    void resolve(const std::unordered_map<std::string, uint32_t> &nameToIndex,
                 std::vector<A830AirFuncConstValue> &out) const {
        out.clear();
        std::unordered_map<uint32_t, A830AirFuncConstValue> merged;
        merged.reserve(byIndex.size() + byName.size());
        for (const auto &[k, val] : byName) {
            auto it = nameToIndex.find(k);
            if (it == nameToIndex.end()) continue;
            A830AirFuncConstValue resolved = val;
            resolved.index = it->second;
            merged[resolved.index] = resolved;
        }
        for (const auto &[idx, val] : byIndex) {
            merged[idx] = val;
        }
        out.reserve(merged.size());
        for (const auto &[idx, val] : merged) {
            (void)idx;
            out.push_back(val);
        }
        std::sort(out.begin(), out.end(),
                  [](const A830AirFuncConstValue &a, const A830AirFuncConstValue &b) {
                      return a.index < b.index;
                  });
    }
};

// Sanitize arbitrary error text into printable single-line ASCII so diagnostic
// logs and NSError fallback strings never fail UTF-8 decoding or corrupt logs.
inline size_t sanitizeDiagText(const char *src, char *dst, size_t dstCap) {
    if (!dst || dstCap == 0u) return 0u;
    if (!src) {
        dst[0] = '\0';
        return 0u;
    }
    size_t w = 0u;
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(src);
         *p != '\0' && w + 1u < dstCap; ++p) {
        const unsigned char c = *p;
        if (c >= 0x20u && c <= 0x7Eu) {
            dst[w++] = static_cast<char>(c);
        } else if (c == '\n' || c == '\r' || c == '\t') {
            dst[w++] = ' ';
        } else if (w + 4u < dstCap) {
            static constexpr char kHex[] = "0123456789abcdef";
            dst[w++] = '\\';
            dst[w++] = 'x';
            dst[w++] = kHex[(c >> 4) & 0xFu];
            dst[w++] = kHex[c & 0xFu];
        } else {
            break;
        }
    }
    dst[w] = '\0';
    return w;
}

} // namespace a830

#endif // A830_FUNC_CONSTANTS_HPP
