// SPDX-License-Identifier: MIT
//
// a830_smoke_kernel.metal -- Real Apple Metal Shading Language (MSL) compute
// kernel compiled via `xcrun --sdk iphoneos metal` to Apple AIR bitcode and
// executed natively on REDMI K90 Adreno 830v2 silicon via A830DirectMetal.bundle
// (zero-libLLVM air2nir + static Mesa 26.3.3 ir3 + A830DirectService SPSC ring).

#include <metal_stdlib>
using namespace metal;

kernel void a830_metal_fma(device const uint *src   [[buffer(0)]],
                           device       uint *dst   [[buffer(1)]],
                           constant     uint &count [[buffer(2)]],
                           uint tid [[thread_position_in_grid]])
{
    if (tid < count) {
        dst[tid] = src[tid] * 3u + 0xA8300000u + tid;
    }
}
