// SPDX-License-Identifier: MIT
//
// a830_air_to_nir.cpp -- Direct zero-libLLVM Apple Metal AIR -> Mesa NIR ->
// static Mesa ir3 compiler targeting Qualcomm SM8750 Adreno 830v2 (0x44050001).
//
// Metal Buffer Binding Convention (Zero Descriptor-Table Indirection):
//   Every Metal `[[buffer(N)]]` (N in 0..31) is passed directly as a 64-bit GPU
//   virtual address in push constant dwords [2*N, 2*N + 1] (`c[N/2].xy` or `.zw`).
//   Reads/writes emit native Adreno 830v2 64-bit `ldg` / `stg` instructions!

#ifndef HAVE_FUNC_ATTRIBUTE_PACKED
#define HAVE_FUNC_ATTRIBUTE_PACKED 1
#endif
#ifndef HAVE_FUNC_ATTRIBUTE_UNUSED
#define HAVE_FUNC_ATTRIBUTE_UNUSED 1
#endif
#ifndef MESA_DEBUG
#define MESA_DEBUG 0
#endif
#ifndef UTIL_ARCH_LITTLE_ENDIAN
#define UTIL_ARCH_LITTLE_ENDIAN 1
#endif
#ifndef UTIL_ARCH_BIG_ENDIAN
#define UTIL_ARCH_BIG_ENDIAN 0
#endif
#ifndef HAVE_PTHREAD
#define HAVE_PTHREAD 1
#endif
#ifndef HAVE_TIMESPEC_GET
#define HAVE_TIMESPEC_GET 1
#endif
#ifndef HAVE_STRUCT_TIMESPEC
#define HAVE_STRUCT_TIMESPEC 1
#endif

#include "a830_air_to_nir.h"
#include "a830_air_bitcode.hpp"

#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "freedreno/ir3/ir3_compiler.h"
#include "util/ralloc.h"

static_assert(sizeof(nir_instr_type) == 1,
              "Mesa libnir.a requires HAVE_FUNC_ATTRIBUTE_PACKED=1 so ENUM_PACKED matches 1-byte enum ABI");

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace {

using namespace a830::air;

// Obtain the internal ir3_compiler * (first nir_options field needed by nir_builder).
// We expose a small helper in a830_ir3_mesa_bridge.c or query via a clean C getter.
extern "C" const struct nir_shader_compiler_options *
a830_mesa_ir3_nir_options(const A830MesaIr3Context *ctx);

uint32_t typeByteSize(const AirModule &mod, int32_t typeId) {
    if (typeId < 0 || static_cast<size_t>(typeId) >= mod.types.size()) return 4u;
    const AirType &t = mod.types[static_cast<size_t>(typeId)];
    switch (t.kind) {
    case AirTypeKind::Void:    return 0u;
    case AirTypeKind::Half:    return 2u;
    case AirTypeKind::Float:   return 4u;
    case AirTypeKind::Double:  return 8u;
    case AirTypeKind::Int:     return std::max<uint32_t>(1u, (t.bits + 7u) / 8u);
    case AirTypeKind::Pointer: return 8u;
    case AirTypeKind::Vector:  return t.count * typeByteSize(mod, t.elemType);
    case AirTypeKind::Array:   return t.count * typeByteSize(mod, t.elemType);
    case AirTypeKind::Struct: {
        uint32_t total = 0u;
        for (int32_t m : t.members) {
            const uint32_t msz = typeByteSize(mod, m);
            const uint32_t align = std::min<uint32_t>(msz ? msz : 1u, 16u);
            total = (total + align - 1u) & ~(align - 1u);
            total += msz;
        }
        return total ? total : 4u;
    }
    default: return 4u;
    }
}

uint32_t typeScalarBitSize(const AirModule &mod, int32_t typeId) {
    if (typeId < 0 || static_cast<size_t>(typeId) >= mod.types.size()) return 32u;
    const AirType &t = mod.types[static_cast<size_t>(typeId)];
    switch (t.kind) {
    case AirTypeKind::Half:    return 16u;
    case AirTypeKind::Float:   return 32u;
    case AirTypeKind::Double:  return 64u;
    case AirTypeKind::Int:
        if (t.bits <= 1u) return 1u;
        if (t.bits <= 8u) return 8u;
        if (t.bits <= 16u) return 16u;
        if (t.bits <= 32u) return 32u;
        return 64u;
    case AirTypeKind::Pointer: return 64u;
    case AirTypeKind::Vector:  return typeScalarBitSize(mod, t.elemType);
    default:                   return 32u;
    }
}

uint32_t typeComponents(const AirModule &mod, int32_t typeId) {
    if (typeId < 0 || static_cast<size_t>(typeId) >= mod.types.size()) return 1u;
    const AirType &t = mod.types[static_cast<size_t>(typeId)];
    if (t.kind == AirTypeKind::Vector && t.count >= 1u && t.count <= 4u) return t.count;
    return 1u;
}

bool typeIsFloat(const AirModule &mod, int32_t typeId) {
    if (typeId < 0 || static_cast<size_t>(typeId) >= mod.types.size()) return false;
    const AirType &t = mod.types[static_cast<size_t>(typeId)];
    if (t.kind == AirTypeKind::Float || t.kind == AirTypeKind::Half || t.kind == AirTypeKind::Double) return true;
    if (t.kind == AirTypeKind::Vector) return typeIsFloat(mod, t.elemType);
    return false;
}

class AirToNirLowerer {
public:
    AirToNirLowerer(const AirModule &mod,
                    const AirFunction &fn,
                    const struct nir_shader_compiler_options *nirOpts,
                    uint32_t localX, uint32_t localY, uint32_t localZ)
        : mod_(mod), fn_(fn), localX_(localX), localY_(localY), localZ_(localZ) {
        mesa_shader_stage stage = MESA_SHADER_COMPUTE;
        if (fn.stage == ShaderStage::Vertex) stage = MESA_SHADER_VERTEX;
        else if (fn.stage == ShaderStage::Fragment) stage = MESA_SHADER_FRAGMENT;

        b_ = nir_builder_init_simple_shader(stage, nirOpts,
                                            fn.name.empty() ? "a830_air_entry" : fn.name.c_str());
        if (stage == MESA_SHADER_COMPUTE) {
            b_.shader->info.workgroup_size[0] = static_cast<uint16_t>(localX_);
            b_.shader->info.workgroup_size[1] = static_cast<uint16_t>(localY_);
            b_.shader->info.workgroup_size[2] = static_cast<uint16_t>(localZ_);
        }
    }

    nir_shader *lower(uint32_t &outBufMask, uint32_t &outMaxBufSlot) {
        outBufMask    = 0u;
        outMaxBufSlot = 0u;

        // 1. Lower function arguments (buffers -> 64-bit push consts, builtins -> NIR sysvals)
        const AirType *ft = (fn_.funcTypeId >= 0 && static_cast<size_t>(fn_.funcTypeId) < mod_.types.size())
            ? &mod_.types[static_cast<size_t>(fn_.funcTypeId)] : nullptr;

        for (uint32_t a = 0; a < fn_.numArgs; ++a) {
            const uint32_t vid = fn_.argValueBase + a;
            const int32_t argTy = (ft && a < ft->members.size()) ? ft->members[a] : -1;
            valTypes_[vid] = argTy;

            // Find matching AIR metadata binding
            const AirParamBinding *pb = nullptr;
            for (const auto &p : fn_.params) {
                if (p.argIndex == a) { pb = &p; break; }
            }

            if (pb && pb->kind == AirParamKind::Buffer) {
                const uint32_t slot = std::min<uint32_t>(pb->locationIndex, 31u);
                outBufMask |= (1u << slot);
                outMaxBufSlot = std::max<uint32_t>(outMaxBufSlot, slot + 1u);
                nir_def *loHi = nir_load_const_ir3(&b_, 2, 32, nir_imm_int(&b_, 0), .base = static_cast<int>(slot * 2u));
                values_[vid] = nir_pack_64_2x32(&b_, loHi);
            } else if (pb && pb->kind == AirParamKind::ThreadPositionInGrid) {
                nir_def *wg  = nir_load_workgroup_id(&b_);
                nir_def *lid = nir_load_local_invocation_id(&b_);
                nir_def *lsz = nir_imm_ivec3(&b_, static_cast<int>(localX_), static_cast<int>(localY_), static_cast<int>(localZ_));
                nir_def *gid = nir_iadd(&b_, nir_imul(&b_, wg, lsz), lid);
                const uint32_t comps = typeComponents(mod_, argTy);
                values_[vid] = (comps == 1u) ? nir_channel(&b_, gid, 0) :
                               (comps == 2u) ? nir_trim_vector(&b_, gid, 2) : gid;
            } else if (pb && pb->kind == AirParamKind::ThreadPositionInThreadgroup) {
                nir_def *lid = nir_load_local_invocation_id(&b_);
                const uint32_t comps = typeComponents(mod_, argTy);
                values_[vid] = (comps == 1u) ? nir_channel(&b_, lid, 0) :
                               (comps == 2u) ? nir_trim_vector(&b_, lid, 2) : lid;
            } else if (pb && pb->kind == AirParamKind::ThreadgroupPositionInGrid) {
                nir_def *wg = nir_load_workgroup_id(&b_);
                const uint32_t comps = typeComponents(mod_, argTy);
                values_[vid] = (comps == 1u) ? nir_channel(&b_, wg, 0) :
                               (comps == 2u) ? nir_trim_vector(&b_, wg, 2) : wg;
            } else if (pb && pb->kind == AirParamKind::ThreadIndexInThreadgroup) {
                values_[vid] = nir_load_local_invocation_index(&b_);
            } else if (pb && pb->kind == AirParamKind::ThreadsPerThreadgroup) {
                nir_def *lsz = nir_imm_ivec3(&b_, static_cast<int>(localX_), static_cast<int>(localY_), static_cast<int>(localZ_));
                const uint32_t comps = typeComponents(mod_, argTy);
                values_[vid] = (comps == 1u) ? nir_channel(&b_, lsz, 0) : lsz;
            } else if (pb && pb->kind == AirParamKind::VertexId) {
                values_[vid] = nir_load_vertex_id(&b_);
            } else if (pb && pb->kind == AirParamKind::InstanceId) {
                values_[vid] = nir_load_instance_id(&b_);
            } else {
                // Fallback: pointer arguments default to sequential buffer slots
                if (argTy >= 0 && static_cast<size_t>(argTy) < mod_.types.size() &&
                    mod_.types[static_cast<size_t>(argTy)].kind == AirTypeKind::Pointer) {
                    const uint32_t slot = std::min<uint32_t>(a, 31u);
                    outBufMask |= (1u << slot);
                    outMaxBufSlot = std::max<uint32_t>(outMaxBufSlot, slot + 1u);
                    nir_def *loHi = nir_load_const_ir3(&b_, 2, 32, nir_imm_int(&b_, 0), .base = static_cast<int>(slot * 2u));
                    values_[vid] = nir_pack_64_2x32(&b_, loHi);
                } else {
                    values_[vid] = nir_imm_intN_t(&b_, 0, typeScalarBitSize(mod_, argTy));
                }
            }
        }

        // 2. Lower basic blocks (straight-line & single-if guard patterns common in Metal kernels)
        if (!lowerBlockRange(0u, static_cast<uint32_t>(fn_.blocks.size()))) {
            ralloc_free(b_.shader);
            return nullptr;
        }

        return b_.shader;
    }

private:
    const AirModule   &mod_;
    const AirFunction &fn_;
    uint32_t           localX_;
    uint32_t           localY_;
    uint32_t           localZ_;
    nir_builder        b_{};

    std::unordered_map<uint32_t, nir_def *> values_;
    std::unordered_map<uint32_t, int32_t>   valTypes_;
    // Track aggregate struct builds for vertex shader return values
    std::unordered_map<uint32_t, std::vector<nir_def *>> aggregates_;

    nir_def *materializeConst(const AirConstant &c) {
        const uint32_t bits = typeScalarBitSize(mod_, c.typeId);
        const uint32_t comps = typeComponents(mod_, c.typeId);
        if (c.isNull || c.isUndef) {
            nir_def *z = nir_imm_intN_t(&b_, 0, bits);
            return (comps > 1u) ? nir_replicate(&b_, z, comps) : z;
        }
        if (c.isFloat) {
            if (bits == 32u) {
                uint32_t raw = static_cast<uint32_t>(c.u64Val);
                float f = 0.0f;
                std::memcpy(&f, &raw, sizeof(f));
                return nir_imm_float(&b_, f);
            }
            return nir_imm_floatN_t(&b_, c.f64Val, bits);
        }
        return nir_imm_intN_t(&b_, c.u64Val, bits);
    }

    nir_def *getVal(uint32_t vid) {
        auto it = values_.find(vid);
        if (it != values_.end()) return it->second;

        auto lit = fn_.localConstants.find(vid);
        if (lit != fn_.localConstants.end()) {
            nir_def *d = materializeConst(lit->second);
            values_[vid] = d;
            valTypes_[vid] = lit->second.typeId;
            return d;
        }
        auto git = mod_.valueConstants.find(vid);
        if (git != mod_.valueConstants.end()) {
            nir_def *d = materializeConst(git->second);
            values_[vid] = d;
            valTypes_[vid] = git->second.typeId;
            return d;
        }
        return nir_imm_int(&b_, 0);
    }

    bool isValFloat(uint32_t vid) const {
        auto it = valTypes_.find(vid);
        if (it != valTypes_.end()) return typeIsFloat(mod_, it->second);
        auto lit = fn_.localConstants.find(vid);
        if (lit != fn_.localConstants.end()) return lit->second.isFloat;
        return false;
    }

    bool lowerBlockRange(uint32_t startBb, uint32_t endBb) {
        uint32_t bb = startBb;
        while (bb < endBb && bb < fn_.blocks.size()) {
            const AirBasicBlock &blk = fn_.blocks[bb];
            uint32_t nextBb = bb + 1u;
            for (const AirInst &inst : blk.insts) {
                if (inst.op == AirInstOp::Br) {
                    if (inst.operands.size() == 1u) {
                        const uint32_t tgt = inst.operands[0];
                        if (tgt > bb && tgt < endBb) {
                            nextBb = tgt;
                        } else {
                            return true; // Structured join reached
                        }
                    } else if (inst.operands.size() >= 3u) {
                        // Structured if/else: Br(trueBb, falseBb, cond)
                        const uint32_t trueBb  = inst.operands[0];
                        const uint32_t falseBb = inst.operands[1];
                        nir_def *cond = getVal(inst.operands[2]);
                        if (cond->bit_size != 1u) {
                            cond = nir_ine_imm(&b_, cond, 0);
                        }
                        if (trueBb == bb + 1u && falseBb > trueBb && falseBb <= endBb) {
                            // Classic bounds-check `if (cond) { body } join:`
                            nir_push_if(&b_, cond);
                            if (!lowerBlockRange(trueBb, falseBb)) return false;
                            nir_pop_if(&b_, NULL);
                            nextBb = falseBb;
                        } else if (falseBb == bb + 1u && trueBb > falseBb && trueBb <= endBb) {
                            nir_push_if(&b_, nir_inot(&b_, cond));
                            if (!lowerBlockRange(falseBb, trueBb)) return false;
                            nir_pop_if(&b_, NULL);
                            nextBb = trueBb;
                        } else {
                            return true;
                        }
                    }
                    break;
                }
                if (!lowerInst(inst)) return false;
                if (inst.op == AirInstOp::Ret || inst.op == AirInstOp::Unreachable) {
                    return true;
                }
            }
            bb = nextBb;
        }
        return true;
    }

    bool lowerInst(const AirInst &inst) {
        switch (inst.op) {
        case AirInstOp::BinOp: {
            nir_def *lhs = getVal(inst.operands[0]);
            nir_def *rhs = getVal(inst.operands[1]);
            const bool flt = isValFloat(inst.operands[0]) || isValFloat(inst.operands[1]);
            nir_def *res = nullptr;
            switch (inst.subOp) {
            case 0u:  res = flt ? nir_fadd(&b_, lhs, rhs) : nir_iadd(&b_, lhs, rhs); break;
            case 1u:  res = flt ? nir_fsub(&b_, lhs, rhs) : nir_isub(&b_, lhs, rhs); break;
            case 2u:  res = flt ? nir_fmul(&b_, lhs, rhs) : nir_imul(&b_, lhs, rhs); break;
            case 3u:  res = flt ? nir_fdiv(&b_, lhs, rhs) : nir_udiv(&b_, lhs, rhs); break;
            case 4u:  res = flt ? nir_fdiv(&b_, lhs, rhs) : nir_idiv(&b_, lhs, rhs); break;
            case 5u:  res = flt ? nir_frem(&b_, lhs, rhs) : nir_umod(&b_, lhs, rhs); break;
            case 6u:  res = flt ? nir_frem(&b_, lhs, rhs) : nir_irem(&b_, lhs, rhs); break;
            case 7u:  res = nir_ishl(&b_, lhs, rhs); break;
            case 8u:  res = nir_ushr(&b_, lhs, rhs); break;
            case 9u:  res = nir_ishr(&b_, lhs, rhs); break;
            case 10u: res = nir_iand(&b_, lhs, rhs); break;
            case 11u: res = nir_ior(&b_, lhs, rhs); break;
            case 12u: res = nir_ixor(&b_, lhs, rhs); break;
            default:  return false;
            }
            values_[inst.resultId] = res;
            auto tit = valTypes_.find(inst.operands[0]);
            if (tit != valTypes_.end()) valTypes_[inst.resultId] = tit->second;
            return true;
        }
        case AirInstOp::UnaryOp: {
            nir_def *src = getVal(inst.operands[0]);
            nir_def *res = (inst.subOp == 0u) ? nir_fneg(&b_, src) : src;
            values_[inst.resultId] = res;
            auto tit = valTypes_.find(inst.operands[0]);
            if (tit != valTypes_.end()) valTypes_[inst.resultId] = tit->second;
            return true;
        }
        case AirInstOp::Cast: {
            nir_def *src = getVal(inst.operands[0]);
            const uint32_t dstBits = typeScalarBitSize(mod_, inst.typeId);
            nir_def *res = src;
            switch (inst.subOp) {
            case 0u:  res = nir_u2uN(&b_, src, dstBits); break;  // TRUNC
            case 1u:  res = nir_u2uN(&b_, src, dstBits); break;  // ZEXT
            case 2u:  res = nir_i2iN(&b_, src, dstBits); break;  // SEXT
            case 3u:  res = nir_f2uN(&b_, src, dstBits); break;  // FPTOUI
            case 4u:  res = nir_f2iN(&b_, src, dstBits); break;  // FPTOSI
            case 5u:  res = nir_u2fN(&b_, src, dstBits); break;  // UITOFP
            case 6u:  res = nir_i2fN(&b_, src, dstBits); break;  // SITOFP
            case 7u:  res = nir_f2fN(&b_, src, dstBits); break;  // FPTRUNC
            case 8u:  res = nir_f2fN(&b_, src, dstBits); break;  // FPEXT
            case 9u:  res = nir_u2uN(&b_, src, dstBits); break;  // PTRTOINT
            case 10u: res = nir_u2uN(&b_, src, 64u); break;      // INTTOPTR
            case 11u: res = src; break;                          // BITCAST
            default:  return false;
            }
            values_[inst.resultId]   = res;
            valTypes_[inst.resultId] = inst.typeId;
            return true;
        }
        case AirInstOp::Gep: {
            if (inst.operands.empty()) return false;
            nir_def *ptr = getVal(inst.operands[0]);
            if (ptr->bit_size != 64u) ptr = nir_u2u64(&b_, ptr);

            int32_t elemTy = inst.typeId;
            if (elemTy < 0) {
                auto pit = valTypes_.find(inst.operands[0]);
                if (pit != valTypes_.end() && pit->second >= 0 &&
                    static_cast<size_t>(pit->second) < mod_.types.size()) {
                    elemTy = mod_.types[static_cast<size_t>(pit->second)].elemType;
                }
            }
            const uint32_t stride = std::max<uint32_t>(1u, typeByteSize(mod_, elemTy));
            nir_def *addr = ptr;
            for (size_t i = 1u; i < inst.operands.size(); ++i) {
                nir_def *idx = getVal(inst.operands[i]);
                nir_def *idx64 = (idx->bit_size == 64u) ? idx : nir_i2i64(&b_, idx);
                nir_def *off64 = (stride == 1u) ? idx64 : nir_imul_imm(&b_, idx64, stride);
                addr = nir_iadd(&b_, addr, off64);
            }
            values_[inst.resultId]   = addr;
            auto pit = valTypes_.find(inst.operands[0]);
            if (pit != valTypes_.end()) valTypes_[inst.resultId] = pit->second;
            return true;
        }
        case AirInstOp::Cmp: {
            nir_def *lhs = getVal(inst.operands[0]);
            nir_def *rhs = getVal(inst.operands[1]);
            nir_def *res = nullptr;
            switch (inst.subOp) {
            // FCMP
            case 1u:  case 9u:  res = nir_feq(&b_, lhs, rhs); break;
            case 2u:  case 10u: res = nir_flt(&b_, rhs, lhs); break;
            case 3u:  case 11u: res = nir_fge(&b_, lhs, rhs); break;
            case 4u:  case 12u: res = nir_flt(&b_, lhs, rhs); break;
            case 5u:  case 13u: res = nir_fge(&b_, rhs, lhs); break;
            case 6u:  case 14u: res = nir_fneu(&b_, lhs, rhs); break;
            // ICMP
            case 32u: res = nir_ieq(&b_, lhs, rhs); break;
            case 33u: res = nir_ine(&b_, lhs, rhs); break;
            case 34u: res = nir_ult(&b_, rhs, lhs); break;
            case 35u: res = nir_uge(&b_, lhs, rhs); break;
            case 36u: res = nir_ult(&b_, lhs, rhs); break;
            case 37u: res = nir_uge(&b_, rhs, lhs); break;
            case 38u: res = nir_ilt(&b_, rhs, lhs); break;
            case 39u: res = nir_ige(&b_, lhs, rhs); break;
            case 40u: res = nir_ilt(&b_, lhs, rhs); break;
            case 41u: res = nir_ige(&b_, rhs, lhs); break;
            default:  return false;
            }
            values_[inst.resultId] = res;
            return true;
        }
        case AirInstOp::Select: {
            nir_def *tval = getVal(inst.operands[0]);
            nir_def *fval = getVal(inst.operands[1]);
            nir_def *cond = getVal(inst.operands[2]);
            if (cond->bit_size != 1u) cond = nir_ine_imm(&b_, cond, 0);
            values_[inst.resultId] = nir_bcsel(&b_, cond, tval, fval);
            auto tit = valTypes_.find(inst.operands[0]);
            if (tit != valTypes_.end()) valTypes_[inst.resultId] = tit->second;
            return true;
        }
        case AirInstOp::Load: {
            nir_def *addr = getVal(inst.operands[0]);
            if (addr->bit_size != 64u) addr = nir_u2u64(&b_, addr);
            int32_t loadTy = inst.typeId;
            if (loadTy < 0) {
                auto pit = valTypes_.find(inst.operands[0]);
                if (pit != valTypes_.end() && pit->second >= 0 &&
                    static_cast<size_t>(pit->second) < mod_.types.size()) {
                    loadTy = mod_.types[static_cast<size_t>(pit->second)].elemType;
                }
            }
            const uint32_t comps = typeComponents(mod_, loadTy);
            const uint32_t bits  = typeScalarBitSize(mod_, loadTy);
            const uint32_t align = std::max<uint32_t>(1u, bits / 8u);
            values_[inst.resultId]   = nir_load_global(&b_, comps, bits, addr, .align_mul = align);
            valTypes_[inst.resultId] = loadTy;
            return true;
        }
        case AirInstOp::Store: {
            nir_def *addr = getVal(inst.operands[0]);
            nir_def *val  = getVal(inst.operands[1]);
            if (addr->bit_size != 64u) addr = nir_u2u64(&b_, addr);
            const uint32_t wmask = (1u << val->num_components) - 1u;
            const uint32_t align = std::max<uint32_t>(1u, val->bit_size / 8u);
            nir_store_global(&b_, val, addr, .write_mask = wmask, .align_mul = align);
            return true;
        }
        case AirInstOp::ExtractElt: {
            nir_def *vec = getVal(inst.operands[0]);
            uint32_t lane = 0u;
            auto lit = fn_.localConstants.find(inst.operands[1]);
            if (lit != fn_.localConstants.end()) lane = static_cast<uint32_t>(lit->second.u64Val);
            else {
                auto git = mod_.valueConstants.find(inst.operands[1]);
                if (git != mod_.valueConstants.end()) lane = static_cast<uint32_t>(git->second.u64Val);
            }
            lane = std::min<uint32_t>(lane, vec->num_components - 1u);
            values_[inst.resultId] = nir_channel(&b_, vec, lane);
            return true;
        }
        case AirInstOp::InsertElt: {
            nir_def *vec = getVal(inst.operands[0]);
            nir_def *elt = getVal(inst.operands[1]);
            uint32_t lane = 0u;
            auto lit = fn_.localConstants.find(inst.operands[2]);
            if (lit != fn_.localConstants.end()) lane = static_cast<uint32_t>(lit->second.u64Val);
            values_[inst.resultId] = nir_vector_insert_imm(&b_, vec, elt, lane);
            return true;
        }
        case AirInstOp::InsertVal: {
            auto agg = aggregates_[inst.operands[0]];
            if (agg.size() <= inst.subOp) agg.resize(inst.subOp + 1u, nullptr);
            agg[inst.subOp] = getVal(inst.operands[1]);
            aggregates_[inst.resultId] = std::move(agg);
            return true;
        }
        case AirInstOp::ExtractVal: {
            auto it = aggregates_.find(inst.operands[0]);
            if (it != aggregates_.end() && inst.subOp < it->second.size() && it->second[inst.subOp]) {
                values_[inst.resultId] = it->second[inst.subOp];
            } else {
                values_[inst.resultId] = nir_imm_int(&b_, 0);
            }
            return true;
        }
        case AirInstOp::Call: {
            const std::string &cn = inst.calleeName;
            if ((cn.find("fma") != std::string::npos || cn.find("fmuladd") != std::string::npos) &&
                inst.operands.size() >= 4u) {
                values_[inst.resultId] = nir_ffma(&b_, getVal(inst.operands[1]),
                                                  getVal(inst.operands[2]), getVal(inst.operands[3]));
            } else if (cn.find("rsqrt") != std::string::npos && inst.operands.size() >= 2u) {
                values_[inst.resultId] = nir_frsq(&b_, getVal(inst.operands[1]));
            } else if (cn.find("sqrt") != std::string::npos && inst.operands.size() >= 2u) {
                values_[inst.resultId] = nir_fsqrt(&b_, getVal(inst.operands[1]));
            } else if (cn.find("sin") != std::string::npos && inst.operands.size() >= 2u) {
                values_[inst.resultId] = nir_fsin(&b_, getVal(inst.operands[1]));
            } else if (cn.find("cos") != std::string::npos && inst.operands.size() >= 2u) {
                values_[inst.resultId] = nir_fcos(&b_, getVal(inst.operands[1]));
            } else if (cn.find("exp2") != std::string::npos && inst.operands.size() >= 2u) {
                values_[inst.resultId] = nir_fexp2(&b_, getVal(inst.operands[1]));
            } else if (cn.find("log2") != std::string::npos && inst.operands.size() >= 2u) {
                values_[inst.resultId] = nir_flog2(&b_, getVal(inst.operands[1]));
            } else if (cn.find("abs") != std::string::npos && inst.operands.size() >= 2u) {
                nir_def *a = getVal(inst.operands[1]);
                values_[inst.resultId] = isValFloat(inst.operands[1]) ? nir_fabs(&b_, a) : nir_iabs(&b_, a);
            } else if (cn.find("min") != std::string::npos && inst.operands.size() >= 3u) {
                nir_def *a = getVal(inst.operands[1]);
                nir_def *c = getVal(inst.operands[2]);
                values_[inst.resultId] = isValFloat(inst.operands[1]) ? nir_fmin(&b_, a, c) : nir_imin(&b_, a, c);
            } else if (cn.find("max") != std::string::npos && inst.operands.size() >= 3u) {
                nir_def *a = getVal(inst.operands[1]);
                nir_def *c = getVal(inst.operands[2]);
                values_[inst.resultId] = isValFloat(inst.operands[1]) ? nir_fmax(&b_, a, c) : nir_imax(&b_, a, c);
            } else if (cn.find("clamp") != std::string::npos && inst.operands.size() >= 4u) {
                nir_def *x = getVal(inst.operands[1]);
                nir_def *lo = getVal(inst.operands[2]);
                nir_def *hi = getVal(inst.operands[3]);
                values_[inst.resultId] = nir_fmin(&b_, nir_fmax(&b_, x, lo), hi);
            } else if (cn.find("barrier") != std::string::npos) {
                nir_barrier(&b_, .execution_scope = SCOPE_WORKGROUP,
                            .memory_scope = SCOPE_WORKGROUP,
                            .memory_semantics = NIR_MEMORY_ACQ_REL,
                            .memory_modes = nir_var_mem_shared);
            } else if (inst.resultId != 0u) {
                values_[inst.resultId] = nir_imm_int(&b_, 0);
            }
            return true;
        }
        case AirInstOp::Ret: {
            if (!inst.operands.empty()) {
                if (fn_.stage == ShaderStage::Fragment) {
                    nir_variable *outVar = nir_variable_create(
                        b_.shader, nir_var_shader_out, glsl_vec4_type(), "color0");
                    outVar->data.location = FRAG_RESULT_DATA0;
                    nir_store_var(&b_, outVar, getVal(inst.operands[0]), 0xF);
                } else if (fn_.stage == ShaderStage::Vertex) {
                    auto ait = aggregates_.find(inst.operands[0]);
                    if (ait != aggregates_.end() && !ait->second.empty()) {
                        for (size_t k = 0; k < ait->second.size(); ++k) {
                            if (!ait->second[k]) continue;
                            nir_variable *outVar = nir_variable_create(
                                b_.shader, nir_var_shader_out, glsl_vec4_type(),
                                k == 0 ? "gl_Position" : "out_var");
                            outVar->data.location = (k == 0) ? VARYING_SLOT_POS : (VARYING_SLOT_VAR0 + static_cast<int>(k - 1));
                            nir_store_var(&b_, outVar, ait->second[k], 0xF);
                        }
                    } else {
                        nir_variable *posVar = nir_variable_create(
                            b_.shader, nir_var_shader_out, glsl_vec4_type(), "gl_Position");
                        posVar->data.location = VARYING_SLOT_POS;
                        nir_store_var(&b_, posVar, getVal(inst.operands[0]), 0xF);
                    }
                }
            }
            return true;
        }
        case AirInstOp::Unreachable:
            return true;
        default:
            return true;
        }
    }
};

} // namespace

extern "C" int32_t a830_air_compile_to_ir3(A830MesaIr3Context *ir3_ctx,
                                           const uint8_t *air_bitcode,
                                           size_t air_bitcode_len,
                                           const char *entry_name,
                                           uint32_t local_size_x,
                                           uint32_t local_size_y,
                                           uint32_t local_size_z,
                                           bool emit_disasm,
                                           struct A830AirCompileResult *out) {
    if (!ir3_ctx || !air_bitcode || air_bitcode_len < 4u || !out) {
        return A830_IR3_ERR_INVALID_ARG;
    }
    std::memset(out, 0, sizeof(*out));

    AirModule mod{};
    if (!decodeAirBitcode(air_bitcode, air_bitcode_len, mod, entry_name) || !mod.valid) {
        out->status = A830_IR3_ERR_COMPILE_FAILED;
        return out->status;
    }

    const AirFunction *fn = (entry_name && entry_name[0] != '\0')
        ? mod.findEntry(entry_name)
        : mod.findFirstEntry(ShaderStage::Unknown);
    if (!fn) {
        fn = mod.findFirstEntry(ShaderStage::Unknown);
    }
    if (!fn) {
        out->status = A830_IR3_ERR_COMPILE_FAILED;
        return out->status;
    }

    const struct nir_shader_compiler_options *nirOpts = a830_mesa_ir3_nir_options(ir3_ctx);
    if (!nirOpts) {
        out->status = A830_IR3_ERR_INVALID_ARG;
        return out->status;
    }

    if (local_size_x == 0u) local_size_x = 64u;
    if (local_size_y == 0u) local_size_y = 1u;
    if (local_size_z == 0u) local_size_z = 1u;

    AirToNirLowerer lowerer(mod, *fn, nirOpts, local_size_x, local_size_y, local_size_z);
    uint32_t bufMask = 0u;
    uint32_t maxSlot = 0u;
    nir_shader *nir = lowerer.lower(bufMask, maxSlot);
    if (!nir) {
        out->status = A830_IR3_ERR_COMPILE_FAILED;
        return out->status;
    }

    const uint32_t pushDwords = maxSlot * 2u;
    const int32_t rc = a830_mesa_ir3_compile_nir(ir3_ctx, nir, pushDwords, emit_disasm, &out->prog);
    out->status           = rc;
    out->buffer_slot_mask = bufMask;
    out->const_buf_mask   = fn->constBufMask;
    out->max_buffer_slot  = maxSlot;
    return rc;
}

extern "C" void a830_air_free_result(struct A830AirCompileResult *res) {
    if (!res) return;
    a830_mesa_ir3_free_program(&res->prog);
    std::memset(res, 0, sizeof(*res));
}
