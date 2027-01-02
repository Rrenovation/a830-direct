// SPDX-License-Identifier: MIT
// AIR compiler pool + MetalPackStore cache, reflection, and PSO compilation factories.
#include "A830MetalCompileInternal.h"
#include "A830MetalPipelines.h"
#include "A830MetalQueue.h"
#include <malloc/malloc.h>
#include <sys/sysctl.h>
#include "A830MetalPackCache.hpp"
#include "air_to_nir/air_cache_cabi.h"
#include "air_to_nir_gen8_errata.h"
#define A830_PM4_NO_ADRENO_ALIASES 1
#include "a830_pm4/a830_hw_regs.h"

static a830::pm4::A830RenderPipelineBundle a830BuildRenderPipelineBundle(
    uint64_t vsIova, const A830AirReflection &vs,
    uint64_t fsIova, const A830AirReflection *fs,
    const A830AirVsFsLinkage *linkage,
    uint32_t sampleCount,
    uint32_t colorCount,
    const A830RenderPipelineMrtState *mrtsIn) {
    a830::pm4::A830RenderPipelineBundle out{};
    auto &pl   = out.pl;
    auto &mrt  = out.mrt;
    auto &link = out.link;
    auto &ext2 = out.ext2;

    pl.vs_va              = vsIova;
    pl.vs_constlen_vec4s  = vs.constlen_vec4s;
    pl.vs_instrlen        = vs.instrlen_blocks ? vs.instrlen_blocks : 1u;
    pl.vs_full_regs       = vs.full_reg_footprint;
    pl.vs_half_regs       = vs.half_reg_footprint;
    pl.vs_branchstack     = vs.branchstack;
    pl.vs_flags           = ((vs.flags & A830_AIR_REFL_EARLY_PREAMBLE) != 0u) ? 1u : 0u;
    pl.vfd_vertex_regid   = vs.vs_vertex_id_regid;
    pl.vfd_instance_regid = vs.vs_instance_id_regid;

    pl.fs_va              = fsIova;
    if (fs) {
        pl.fs_constlen_vec4s       = fs->constlen_vec4s;
        pl.fs_instrlen             = fs->instrlen_blocks ? fs->instrlen_blocks : 1u;
        pl.fs_full_regs            = fs->full_reg_footprint;
        pl.fs_half_regs            = fs->half_reg_footprint;
        pl.fs_branchstack          = fs->branchstack;
        pl.fs_flags                = (((fs->flags & A830_AIR_REFL_EARLY_PREAMBLE) != 0u) ? 1u : 0u) |
                                     ((fs->fs_mrt_half_mask & 1u) ? (1u << 2) : 0u) |
                                     ((fs->fb_fetch_mask & 0xFFu) << 8);
        pl.ps_ij_persp_pixel_regid = fs->fs_ij_regid[0];
        pl.ps_output_regid         = fs->fs_mrt_regid[0] & 0xFFu;
        pl.ps_sysval_regs          = fs->fs_sysval_regs_count;
    } else {
        pl.ps_ij_persp_pixel_regid = A830_AIR_INVALID_REGID;
        pl.ps_output_regid         = A830_AIR_INVALID_REGID;
    }

    if (linkage) {
        pl.vpc_stride     = linkage->stride_in_vpc;
        pl.pos_loc        = linkage->pos_loc;
        pl.psize_loc      = linkage->psize_loc;
        pl.num_nonpos_var = linkage->num_nonpos_var;
        pl.vs_out_count   = linkage->vs_out_count;
        for (uint32_t i = 0; i < 4u; ++i) {
            pl.vs_out_reg[i] = linkage->vs_out_reg[i];
            pl.vs_vpc_dst[i] = linkage->vs_vpc_dst[i];
        }
        link.sp_out_reg_count = linkage->sp_out_reg_count;
        link.sp_vpc_dst_count = linkage->sp_vpc_dst_count;
        link.layer_loc        = linkage->layer_loc;
        link.viewport_loc     = linkage->viewport_loc;
        link.primid_loc       = linkage->primid_loc;
        link.viewid_loc       = linkage->viewid_loc;
        std::memcpy(link.vs_out_reg,       linkage->vs_out_reg,       sizeof(link.vs_out_reg));
        std::memcpy(link.vs_vpc_dst,       linkage->vs_vpc_dst,       sizeof(link.vs_vpc_dst));
        std::memcpy(link.vpc_interp_mode,  linkage->vpc_interp_mode,  sizeof(link.vpc_interp_mode));
        std::memcpy(link.vpc_ps_repl_mode, linkage->vpc_ps_repl_mode, sizeof(link.vpc_ps_repl_mode));
        std::memcpy(link.varmask,          linkage->varmask,          sizeof(link.varmask));
        link.flags |= A830_LINK_FLAG_HAS_VARMASK;
        ext2.clip_mask        = linkage->clip_mask;
        ext2.clip_dist_03_loc = linkage->clip_dist_03_loc;
        ext2.clip_dist_47_loc = linkage->clip_dist_47_loc;
    } else {
        const uint32_t posReg = vs.vs_pos_regid & 0xFFu;
        pl.psize_loc          = 0xFFu;
        link.layer_loc        = 0xFFu;
        link.viewport_loc     = 0xFFu;
        link.primid_loc       = 0xFFu;
        link.viewid_loc       = 0xFFu;
        ext2.clip_dist_03_loc = 0xFFu;
        ext2.clip_dist_47_loc = 0xFFu;
        if (posReg != A830_AIR_INVALID_REGID) {
            pl.pos_loc             = 0u;
            pl.vpc_stride          = 4u;
            pl.vs_out_count        = 1u;
            pl.vs_out_reg[0]       = posReg | (0xFu << 8u);
            pl.vs_vpc_dst[0]       = 0u;
            link.sp_out_reg_count  = 1u;
            link.sp_vpc_dst_count  = 1u;
            link.vs_out_reg[0]     = pl.vs_out_reg[0];
            link.vs_vpc_dst[0]     = 0u;
            link.flags            |= A830_LINK_FLAG_HAS_VARMASK;
        } else {
            pl.pos_loc             = 0xFFu;
        }
    }

    if (fs) {
        link.fs_fragcoord_compmask   = fs->fs_fragcoord_compmask;
        link.fs_face_regid           = fs->fs_face_regid;
        link.fs_sample_id_regid      = fs->fs_sample_id_regid;
        link.fs_sample_mask_in_regid = fs->fs_sample_mask_in_regid;
        link.fs_coord_xy_regid       = fs->fs_coord_xy_regid;
        link.fs_coord_zw_regid       = fs->fs_coord_zw_regid;
        link.fs_stencilref_regid     = fs->fs_stencilref_regid;
        for (uint32_t i = 0; i < 7u; ++i) link.fs_ij_regid[i] = fs->fs_ij_regid[i];
        if (fs->flags & A830_AIR_REFL_FRAG_FACE)      link.flags |= A830_LINK_FLAG_FRAG_FACE;
        if (fs->flags & A830_AIR_REFL_SAMPLE_SHADING) link.flags |= A830_LINK_FLAG_SAMPLE_SHADING;
        if (fs->flags & A830_AIR_REFL_NEED_PIXLOD)    link.flags |= A830_LINK_FLAG_NEED_PIXLOD;
        if (fs->flags & A830_AIR_REFL_NEED_FULL_QUAD) link.flags |= A830_LINK_FLAG_NEED_FULL_QUAD;
        if (fs->flags & A830_AIR_REFL_DUAL_SRC_BLEND) link.flags |= A830_LINK_FLAG_DUAL_SRC_BLEND;
        if (fs->flags & A830_AIR_REFL_NO_EARLYZ)      link.flags |= A830_LINK_FLAG_FORCE_LATE_Z;
        if (fs->flags & A830_AIR_REFL_HAS_KILL)       link.flags |= A830_LINK_FLAG_FS_HAS_KILL;
    } else {
        link.fs_face_regid           = A830_AIR_INVALID_REGID;
        link.fs_sample_id_regid      = A830_AIR_INVALID_REGID;
        link.fs_sample_mask_in_regid = A830_AIR_INVALID_REGID;
        link.fs_coord_xy_regid       = A830_AIR_INVALID_REGID;
        link.fs_coord_zw_regid       = A830_AIR_INVALID_REGID;
        link.fs_stencilref_regid     = A830_AIR_INVALID_REGID;
        for (uint32_t i = 0; i < 7u; ++i) link.fs_ij_regid[i] = A830_AIR_INVALID_REGID;
    }

    pl.cull_mode        = A830_CB_CULL_NONE;
    pl.front_facing_cw  = 1u;
    pl.fill_mode        = 0u;
    pl.sample_count     = sampleCount ? sampleCount : 1u;
    pl.color_write_mask = 0xFu;
    pl.mrt0_format      = A830_CB_FMT_BGRA8_UNORM;

    mrt.mrt_count     = (colorCount > 8u) ? 8u : colorCount;
    mrt.fs_depth_regid = fs ? fs->fs_depth_regid : A830_AIR_INVALID_REGID;
    mrt.fs_smask_regid = fs ? fs->fs_smask_out_regid : A830_AIR_INVALID_REGID;
    for (uint32_t i = 0; i < mrt.mrt_count; ++i) {
        if (mrtsIn) {
            mrt.mrts[i] = mrtsIn[i];
        } else {
            mrt.mrts[i].pixel_format     = A830_CB_FMT_BGRA8_UNORM;
            mrt.mrts[i].color_write_mask = 0xFu;
        }
        if (fs) {
            mrt.mrts[i].ps_output_regid = static_cast<uint8_t>(fs->fs_mrt_regid[i] & 0xFFu);
            mrt.mrts[i].ps_output_half  = ((fs->fs_mrt_half_mask & (1u << i)) != 0u) ? 1u : 0u;
        } else {
            mrt.mrts[i].ps_output_regid = static_cast<uint8_t>(A830_AIR_INVALID_REGID);
        }
    }
    if (mrt.mrt_count > 0u) {
        pl.mrt0_format      = mrt.mrts[0].pixel_format;
        pl.color_write_mask = mrt.mrts[0].color_write_mask;
        pl.blend_enable     = mrt.mrts[0].blend_enable;
        pl.src_rgb_factor   = mrt.mrts[0].src_rgb_factor;
        pl.dst_rgb_factor   = mrt.mrts[0].dst_rgb_factor;
        pl.rgb_blend_op     = mrt.mrts[0].rgb_blend_op;
        pl.src_alpha_factor = mrt.mrts[0].src_alpha_factor;
        pl.dst_alpha_factor = mrt.mrts[0].dst_alpha_factor;
        pl.alpha_blend_op   = mrt.mrts[0].alpha_blend_op;
    }

    ext2.vs_driver_param_offset_vec4 = vs.vs_driver_param_offset_vec4;
    ext2.vs_driver_param_dwords      = vs.vs_driver_param_dwords;
    if (vs.flags & A830_AIR_REFL_WRITES_PSIZE) ext2.ext2_flags |= A830_EXT2_FLAG_HAS_PSIZE;
    if (fs && fs->outputs && fs->output_count > 0u) {
        uint32_t outConstMask = 0u;
        for (uint32_t oi = 0u; oi < fs->output_count; ++oi) {
            const auto &o = fs->outputs[oi];
            if (o.aliased_components != 0u && o.slot >= 4u && o.location < 8u) {
                outConstMask |= ((o.aliased_components & 0xFu) << (o.location * 4u));
            }
        }
        ext2.reserved0 = outConstMask;
    }
    return out;
}

static inline bool a830BakeInlineSamplerDesc(const A830AirInlineSamplerInfo &is, uint32_t outDesc[16]) {
    auto mapAirAddr = [](uint32_t a) -> uint32_t {
        switch (a) {
        case 0u: return A830_DESC_ADDR_CLAMP_TO_BORDER; // AIR clamp_to_zero
        case 1u: return A830_DESC_ADDR_CLAMP_TO_EDGE;   // AIR clamp_to_edge
        case 2u: return A830_DESC_ADDR_REPEAT;          // AIR repeat
        case 3u: return A830_DESC_ADDR_MIRROR_REPEAT;   // AIR mirrored_repeat
        case 4u: return A830_DESC_ADDR_CLAMP_TO_BORDER; // AIR clamp_to_border
        case 5u: return A830_DESC_ADDR_MIRROR_CLAMP;    // AIR mirrored_clamp_to_edge
        default: return A830_DESC_ADDR_CLAMP_TO_EDGE;
        }
    };
    auto mapAirCmp = [](uint32_t c) -> uint32_t {
        switch (c) {
        case 0u: return A830_CB_COMPARE_NEVER;
        case 1u: return A830_CB_COMPARE_LESS;
        case 2u: return A830_CB_COMPARE_LESS_EQUAL;
        case 3u: return A830_CB_COMPARE_GREATER;
        case 4u: return A830_CB_COMPARE_GREATER_EQUAL;
        case 5u: return A830_CB_COMPARE_EQUAL;
        case 6u: return A830_CB_COMPARE_NOT_EQUAL;
        default: return A830_CB_COMPARE_ALWAYS;
        }
    };
    const bool anyZeroBorder = (is.address_s == 0u || is.address_t == 0u || is.address_r == 0u);
    A830SamplerDescParams sp{};
    sp.min_filter          = is.min_filter;
    sp.mag_filter          = is.mag_filter;
    sp.mip_filter          = is.mip_filter;
    sp.max_anisotropy      = is.max_anisotropy ? is.max_anisotropy : 1u;
    sp.addr_s              = mapAirAddr(is.address_s);
    sp.addr_t              = mapAirAddr(is.address_t);
    sp.addr_r              = mapAirAddr(is.address_r);
    sp.compare_enable      = (is.compare_func < 8u) ? 1u : 0u;
    sp.compare_func        = mapAirCmp(is.compare_func);
    sp.unnormalized_coords = is.unnormalized_coords;
    sp.border_color        = anyZeroBorder ? A830_BORDER_TRANSPARENT_BLACK : is.border_color;
    sp.lod_min_clamp       = is.lod_min;
    sp.lod_max_clamp       = is.lod_max;
    const A830EmitStatus pst = a830_pack_sampler_descriptor(&sp, outDesc);
    if (pst != A830_EMIT_OK) {
        a830LogDiagOnce("[A830DirectMetal] inline sampler pack FAIL-FAST slot=%u set=%u min=%u mag=%u mip=%u st=%d",
                        is.desc_slot, is.desc_set, is.min_filter, is.mag_filter, is.mip_filter,
                        static_cast<int>(pst));
        return false;
    }
    return true;
}

static inline bool a830ValidateTexMipTableBindings(const A830AirBinding *bindings,
                                                   uint32_t count,
                                                   uint32_t expectedDescSet,
                                                   const char *stageTag,
                                                   const char *fnName,
                                                   NSError **error) {
    for (uint32_t i = 0u; i < count; ++i) {
        const A830AirBinding &b = bindings[i];
        if (b.kind != A830_AIR_BIND_TEX_MIP_TABLE) continue;
        if (b.metal_index >= 32u || b.desc_slot != 232u || b.buffer_size != 16u ||
            b.desc_set != expectedDescSet) {
            a830LogDiagOnce("[A830DirectMetal] %s FAIL-FAST invalid tex_mip_table fn=%s metal=%u set=%u(exp=%u) slot=%u sz=%u",
                            stageTag, fnName, b.metal_index, b.desc_set, expectedDescSet,
                            b.desc_slot, b.buffer_size);
            if (error) {
                *error = [NSError errorWithDomain:@"A830DirectMetal" code:3
                                         userInfo:@{NSLocalizedDescriptionKey: @"Invalid NM_AIR_BIND_TEX_MIP_TABLE reflection metadata"}];
            }
            return false;
        }
    }
    return true;
}

static constexpr const char *kA830SharedRootPackDir = "/private/var/db/a830-air-cache/pack";

A830_INTERNAL bool a830AirPoolCreateCb(uint32_t chipId, A830AirCompiler **outCompiler, void * /*ctx*/) {
    return a830_air_compiler_create(chipId, outCompiler) == A830_AIR_OK && (*outCompiler != nullptr);
}

A830_INTERNAL void a830AirPoolDestroyCb(A830AirCompiler *compiler, void * /*ctx*/) {
    if (compiler) a830_air_compiler_destroy(compiler);
}

A830_INTERNAL dispatch_queue_t a830AirCompileQueue(void) {
    static dispatch_queue_t q = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
            DISPATCH_QUEUE_CONCURRENT, QOS_CLASS_USER_INITIATED, 0);
        q = dispatch_queue_create("com.a830direct.air.compile", attr);
    });
    return q;
}

static dispatch_queue_t a830AsyncPsoQueue(void) {
    static dispatch_queue_t q = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
            DISPATCH_QUEUE_CONCURRENT, QOS_CLASS_USER_INITIATED, 0);
        q = dispatch_queue_create("com.a830direct.async-pso", attr);
    });
    return q;
}

static a830_metal_cache::LargeStackWorker sA830SlotStackWorkers[a830_air_pool::AirCompilerPool<A830AirCompiler>::kMaxWorkers] = {
    A830_LARGE_STACK_WORKER_INIT, A830_LARGE_STACK_WORKER_INIT,
    A830_LARGE_STACK_WORKER_INIT, A830_LARGE_STACK_WORKER_INIT,
    A830_LARGE_STACK_WORKER_INIT, A830_LARGE_STACK_WORKER_INIT,
    A830_LARGE_STACK_WORKER_INIT, A830_LARGE_STACK_WORKER_INIT,
};

struct A830CompilePackHandles {
    a830_metal_cache::CacheTarget     target;
    a830_metal_cache::MetalPackStore *writablePack;
    a830_metal_cache::MetalPackStore *sysSeedPack;
    bool                             isRootSharedPack;
    std::string                      writablePackDir;
    std::atomic<uint64_t>            packHits;
    std::atomic<uint64_t>            seedHits;
    std::atomic<uint64_t>            compileMisses;
};

static A830CompilePackHandles *a830GetPackHandles(void) {
    static A830CompilePackHandles *sHandles = nullptr;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        sHandles = new A830CompilePackHandles{};
        sHandles->writablePack     = nullptr;
        sHandles->sysSeedPack      = nullptr;
        sHandles->isRootSharedPack = false;
        sHandles->packHits.store(0ULL, std::memory_order_relaxed);
        sHandles->seedHits.store(0ULL, std::memory_order_relaxed);
        sHandles->compileMisses.store(0ULL, std::memory_order_relaxed);

        a830_metal_cache::CacheEnvInputs in{};
        const char *disableEnv = std::getenv("A830_DISABLE_DISK_CACHE");
        in.disable_disk_cache = (disableEnv && disableEnv[0] == '1');
        const char *dirEnv = std::getenv("A830_AIR_CACHE_DIR");
        if (dirEnv && dirEnv[0] != '\0') {
            in.explicit_cache_dir.assign(dirEnv);
        }
        in.euid = ::geteuid();
        in.uid  = ::getuid();
        in.pid  = static_cast<unsigned long>(::getpid());
        char osBuf[128]{};
        size_t osLen = sizeof(osBuf) - 1u;
        if (::sysctlbyname("kern.osversion", osBuf, &osLen, nullptr, 0) == 0 && osLen > 0u) {
            osBuf[osLen] = '\0';
            in.os_version.assign(osBuf);
        } else {
            in.os_version = "ios26";
        }
        char darwinCache[PATH_MAX]{};
        if (::confstr(_CS_DARWIN_USER_CACHE_DIR, darwinCache, sizeof(darwinCache)) > 0 && darwinCache[0] != '\0') {
            in.darwin_cache_dir.assign(darwinCache);
        }
        NSArray<NSString *> *caches = NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES);
        if (caches.count > 0 && caches[0].UTF8String) {
            in.user_caches_dir.assign(caches[0].UTF8String);
        }
        NSString *tmpDir = NSTemporaryDirectory();
        if (tmpDir && tmpDir.length > 0 && tmpDir.UTF8String) {
            in.tmp_dir.assign(tmpDir.UTF8String);
        }
        NSBundle *mb = [NSBundle mainBundle];
        if (mb.bundleIdentifier && mb.bundleIdentifier.UTF8String) {
            in.main_bundle_id.assign(mb.bundleIdentifier.UTF8String);
            in.enclosing_bundle_id = a830_metal_cache::derive_enclosing_bundle_id_fallback(in.main_bundle_id);
        }
        // Persistent root-shared cache on K90 survives reboots and seeds SpringBoard/apps
        if (in.euid == 0u || in.euid == 88u) {
            (void)::mkdir("/private/var/db/a830-air-cache", 0755);
            (void)::chmod("/private/var/db/a830-air-cache", 0755);
            in.windowserver_root = "/private/var/db/a830-air-cache";
        }

        sHandles->target = a830_metal_cache::select_cache_target(in);

        // Prefer zero-mmap flock MetalPackStore in every writable mode (zero mkdir/rename churn)
        std::string packDir;
        if (sHandles->target.mode == a830_metal_cache::CacheMode::WindowServerDir) {
            (void)::mkdir(kA830SharedRootPackDir, 0755);
            (void)::chmod(kA830SharedRootPackDir, 0755);
            packDir = kA830SharedRootPackDir;
            sHandles->isRootSharedPack = true;
        } else if (sHandles->target.mode == a830_metal_cache::CacheMode::MetalPack &&
                   !sHandles->target.pack_dir.empty()) {
            packDir = sHandles->target.pack_dir;
        } else if ((sHandles->target.mode == a830_metal_cache::CacheMode::Dir ||
                    sHandles->target.mode == a830_metal_cache::CacheMode::TmpDir ||
                    sHandles->target.mode == a830_metal_cache::CacheMode::ExplicitDir) &&
                   !sHandles->target.air_dir.empty()) {
            packDir = sHandles->target.air_dir;
        }

        if (!packDir.empty()) {
            sHandles->writablePackDir = packDir;
            sHandles->writablePack = new a830_metal_cache::MetalPackStore(packDir, "functions0", /*read_only=*/false);
        }
        if (!sHandles->isRootSharedPack && sHandles->target.mode != a830_metal_cache::CacheMode::Disabled) {
            if (::access(kA830SharedRootPackDir, R_OK | X_OK) == 0) {
                sHandles->sysSeedPack = new a830_metal_cache::MetalPackStore(
                    kA830SharedRootPackDir, "functions0", /*read_only=*/true);
            }
        }
    });
    return sHandles;
}

static inline uint64_t a830AirIdleTeardownNs(uint64_t defaultNs) {
    const char *env = std::getenv("A830_AIR_COMPILER_IDLE_MS");
    if (env && env[0] != '\0') {
        char *endp = nullptr;
        unsigned long long ms = std::strtoull(env, &endp, 10);
        if (endp && endp != env && ms >= 10ULL && ms <= 600000ULL) {
            return ms * 1000000ULL;
        }
    }
    return defaultNs ? defaultNs : (60000ULL * 1000000ULL);
}

static void a830ArmAirPoolTeardown(A830DirectMetalDevice *dev, uint64_t delayNs) {
    if (!dev || delayNs == 0ULL) return;
    __weak A830DirectMetalDevice *weakDev = dev;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(delayNs)),
                   a830AirCompileQueue(), ^{
        A830DirectMetalDevice *strongDev = weakDev;
        if (!strongDev || !strongDev->_airCompilerPoolReady) return;
        uint64_t rearmNs = 0ULL;
        const uint32_t destroyed = strongDev->_airCompilerPool.teardownIdle(
            clock_gettime_nsec_np(CLOCK_UPTIME_RAW),
            a830AirIdleTeardownNs(strongDev->_airIdleTeardownNs), &rearmNs);
        if (destroyed > 0u) {
            malloc_zone_pressure_relief(nullptr, 0);
        }
        if (rearmNs > 0ULL) {
            a830ArmAirPoolTeardown(strongDev, rearmNs);
        }
    });
}

// Process-local negative cache for compile requests refused by nm_air_compile
// (verbatim pattern from Snapdragon-Hackintosh NativeMetal-x1e-fix-compile-budget.patch).
static pthread_mutex_t sA830AirFailedLock = PTHREAD_MUTEX_INITIALIZER;
static std::unordered_map<std::string, A830AirStatus> &a830AirFailedKeys(void) {
    static auto *keys = new std::unordered_map<std::string, A830AirStatus>();
    return *keys;
}
static bool a830AirFailedBefore(const A830AirCacheKey &key, A830AirStatus *outSt) {
    pthread_mutex_lock(&sA830AirFailedLock);
    auto &m = a830AirFailedKeys();
    auto it = m.find(std::string(reinterpret_cast<const char *>(key.bytes), sizeof(key.bytes)));
    const bool found = (it != m.end());
    if (found && outSt) *outSt = it->second;
    pthread_mutex_unlock(&sA830AirFailedLock);
    return found;
}
static void a830AirNoteFailure(const A830AirCacheKey &key, A830AirStatus st) {
    pthread_mutex_lock(&sA830AirFailedLock);
    auto &m = a830AirFailedKeys();
    if (m.size() < 1024u) {
        m.emplace(std::string(reinterpret_cast<const char *>(key.bytes), sizeof(key.bytes)), st);
    }
    pthread_mutex_unlock(&sA830AirFailedLock);
}

A830_INTERNAL A830AirStatus a830CompileAirPooled(A830DirectMetalDevice *dev,
                                        const A830AirCompileRequest *req,
                                        A830AirCompiledShader *outShader,
                                        int *outCacheHit) {
    if (outCacheHit) *outCacheHit = 0;
    if (!dev || !dev->_airCompilerPoolReady || !req || !outShader) {
        return A830_AIR_ERR_INVALID_ARGUMENT;
    }
    std::memset(outShader, 0, sizeof(*outShader));

    A830CompilePackHandles *ph = a830GetPackHandles();
    const bool captureDebug = (req->flags & (A830_AIR_FLAG_CAPTURE_DISASM | A830_AIR_FLAG_CAPTURE_NIR)) != 0u;
    A830AirCacheKey key{};
    bool haveKey = false;
    if (!captureDebug) {
        haveKey = (a830_air_cache_compute_key(A830_AIR_CHIP_ADRENO_830, req, &key) == A830_AIR_OK);
    }

    // 0. Process-local negative cache: never re-run a multi-ms compile that already failed in this process.
    A830AirStatus prevFail = A830_AIR_OK;
    if (haveKey && a830AirFailedBefore(key, &prevFail)) {
        outShader->error_detail_utf8 = strdup("cached prior compile failure");
        return prevFail;
    }

    // 1. Fast zero-mmap flock MetalPackStore lookup (zero compiler init on warm boot!)
    if (haveKey && ph && ph->writablePack) {
        std::vector<uint8_t> blob;
        if (ph->writablePack->load(key.bytes, blob)) {
            if (a830_air_cache_decode_blob(blob.data(), blob.size(), A830_AIR_CHIP_ADRENO_830, &key, outShader) == A830_AIR_CACHE_HIT) {
                ph->packHits.fetch_add(1ULL, std::memory_order_relaxed);
                if (outCacheHit) *outCacheHit = 1;
                return A830_AIR_OK;
            }
        }
    }
    // 2. Read-only shared system seed pack (SpringBoard/apps reuse backboardd pre-warmed shaders)
    if (haveKey && ph && ph->sysSeedPack) {
        std::vector<uint8_t> blob;
        if (ph->sysSeedPack->load(key.bytes, blob)) {
            if (a830_air_cache_decode_blob(blob.data(), blob.size(), A830_AIR_CHIP_ADRENO_830, &key, outShader) == A830_AIR_CACHE_HIT) {
                ph->seedHits.fetch_add(1ULL, std::memory_order_relaxed);
                if (outCacheHit) *outCacheHit = 1;
                return A830_AIR_OK;
            }
        }
    }

    // 3. Cold compile via lock-striped AirCompilerPool + per-slot persistent 16 MiB LargeStackWorker
    auto lease = dev->_airCompilerPool.acquire(A830_AIR_CHIP_ADRENO_830, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    if (!lease.valid()) {
        return A830_AIR_ERR_BACKEND_UNAVAILABLE;
    }

    struct CompileJob {
        A830AirCompiler             *compiler;
        const A830AirCompileRequest *req;
        A830AirCompiledShader       *out;
        A830AirStatus                status;
    } job{ lease.compiler, req, outShader, A830_AIR_ERR_IR3_COMPILE_FAILED };

    const uint32_t workerIdx = static_cast<uint32_t>(lease.slot) %
                               a830_air_pool::AirCompilerPool<A830AirCompiler>::kMaxWorkers;
    a830_metal_cache::large_stack_worker_run(
        &sA830SlotStackWorkers[workerIdx],
        [](void *arg) {
            auto *j = static_cast<CompileJob *>(arg);
            j->status = a830_air_compile(j->compiler, j->req, j->out);
        },
        &job,
        a830_metal_cache::kLargeStackDefaultBytes);

    bool needArmTeardown = false;
    dev->_airCompilerPool.release(lease, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), &needArmTeardown);
    if (needArmTeardown) {
        a830ArmAirPoolTeardown(dev, a830AirIdleTeardownNs(dev->_airIdleTeardownNs));
    }
    if (job.status != A830_AIR_OK) {
        malloc_zone_pressure_relief(nullptr, 0);
    }

    if (job.status != A830_AIR_OK && haveKey &&
        job.status != A830_AIR_ERR_BACKEND_UNAVAILABLE &&
        job.status != A830_AIR_ERR_OUT_OF_MEMORY) {
        a830AirNoteFailure(key, job.status);
    }

    if (job.status == A830_AIR_OK) {
        if (ph) ph->compileMisses.fetch_add(1ULL, std::memory_order_relaxed);
        if (haveKey && ph && ph->writablePack) {
            uint8_t *blob = nullptr;
            size_t blobSz = 0u;
            if (a830_air_cache_encode_blob(&key, outShader, &blob, &blobSz) == A830_AIR_CACHE_STORED &&
                blob && blobSz > 0u) {
                const auto storeSt = ph->writablePack->store(key.bytes, blob, blobSz);
                std::free(blob);
                if (ph->isRootSharedPack &&
                    (storeSt == a830_metal_cache::PackStoreStatus::Stored ||
                     storeSt == a830_metal_cache::PackStoreStatus::AlreadyPresent)) {
                    static std::atomic<bool> sChmodDone{false};
                    if (!sChmodDone.exchange(true, std::memory_order_acq_rel)) {
                        (void)::chmod((ph->writablePackDir + "/functions0.data").c_str(), 0644);
                        (void)::chmod((ph->writablePackDir + "/functions0.list").c_str(), 0644);
                    }
                }
            }
        }
    }
    return job.status;
}

A830_INTERNAL void a830GetInitialAirCacheInfo(std::string &outDir, const char **outModeName) {
    A830CompilePackHandles *ph = a830GetPackHandles();
    outDir = ph ? ph->writablePackDir : std::string();
    if (outModeName) *outModeName = ph ? ph->target.mode_name() : "none";
}

@implementation A830DirectMetalComputeReflection
- (instancetype)initWithBindings:(NSArray *)bindings {
    self = [super init];
    if (self) {
        _bindings = bindings ? [bindings copy] : @[];
    }
    return self;
}
- (NSArray *)bindings { return _bindings; }
- (NSArray *)arguments { return _bindings; }
@end

@implementation A830DirectMetalRenderReflection
- (instancetype)initWithVertexBindings:(NSArray *)vb fragmentBindings:(NSArray *)fb {
    self = [super init];
    if (self) {
        _vertexBindings = vb ? [vb copy] : @[];
        _fragmentBindings = fb ? [fb copy] : @[];
    }
    return self;
}
- (NSArray *)vertexBindings { return _vertexBindings; }
- (NSArray *)vertexArguments { return _vertexBindings; }
- (NSArray *)fragmentBindings { return _fragmentBindings; }
- (NSArray *)fragmentArguments { return _fragmentBindings; }
@end

static NSArray *a830BuildReflectionBindings(const A830AirReflection &r) {
    NSMutableArray *arr = [NSMutableArray arrayWithCapacity:r.binding_count];
    if (!r.bindings || r.binding_count == 0u) return arr;
    Class texCls = objc_getClass("MTLTextureBindingInternal");
    Class bufCls = objc_getClass("MTLBufferBindingInternal");
    Class tgCls  = objc_getClass("MTLThreadgroupMemoryBindingInternal");
    Class bndCls = objc_getClass("MTLBindingInternal");

    for (uint32_t i = 0u; i < r.binding_count; ++i) {
        const A830AirBinding &b = r.bindings[i];
        // Skip internal synthetic compiler bindings that are not user MSL parameters.
        if (b.kind == A830_AIR_BIND_INLINE_SAMPLER ||
            b.kind == A830_AIR_BIND_FRAMEBUFFER_FETCH ||
            b.kind == A830_AIR_BIND_ARGBUF_TP_PTR ||
            b.kind == A830_AIR_BIND_TEX_MIP_TABLE) {
            continue;
        }
        if (std::strcmp(b.name, "__nm_buf_va_table") == 0 ||
            std::strcmp(b.name, "__nm_tex_mip_table") == 0) {
            continue;
        }

        NSString *name = nil;
        if (b.name[0] != '\0') {
            name = a830SafeNSString(b.name, nil);
        }
        if (!name) {
            const char *pfx = "arg";
            if (b.kind == A830_AIR_BIND_TEXTURE) pfx = "texture";
            else if (b.kind == A830_AIR_BIND_SAMPLER) pfx = "sampler";
            else if (b.kind == A830_AIR_BIND_BUFFER_THREADGROUP) pfx = "threadgroup";
            else if (b.kind == A830_AIR_BIND_IMAGEBLOCK) pfx = "imageblock";
            else pfx = "buffer";
            name = [NSString stringWithFormat:@"%s_%u", pfx, b.metal_index];
        }

        // Metal MTLBindingAccess: ReadOnly=0, ReadWrite=1, WriteOnly=2
        NSUInteger access = 0u;
        const bool canR = (b.access & A830_AIR_ACCESS_READ) != 0u;
        const bool canW = (b.access & A830_AIR_ACCESS_WRITE) != 0u;
        if (canR && canW) access = 1u;
        else if (canW && !canR) access = 2u;
        else access = 0u;

        id obj = nil;
        if (b.kind == A830_AIR_BIND_TEXTURE && texCls) {
            NSUInteger tt = MTLTextureType2D;
            switch (b.tex_dim) {
                case 1u: tt = b.tex_array ? MTLTextureType1DArray : MTLTextureType1D; break;
                case 2u: tt = b.tex_array ? MTLTextureType2DArray : MTLTextureType2D; break;
                case 3u: tt = MTLTextureType3D; break;
                case 4u: tt = b.tex_array ? MTLTextureTypeCubeArray : MTLTextureTypeCube; break;
                case 5u: tt = MTLTextureTypeTextureBuffer; break;
                case 6u: tt = b.tex_array ? MTLTextureType2DMultisampleArray : MTLTextureType2DMultisample; break;
                default: tt = MTLTextureType2D; break;
            }
            obj = [[texCls alloc] initWithName:name
                                        access:access
                                      isActive:YES
                                 locationIndex:b.metal_index
                                     arraySize:1u
                                      dataType:MTLDataTypeFloat
                                   textureType:tt
                                isDepthTexture:NO];
        } else if ((b.kind == A830_AIR_BIND_BUFFER_DEVICE ||
                    b.kind == A830_AIR_BIND_BUFFER_CONSTANT ||
                    b.kind == A830_AIR_BIND_ARGUMENT_BUFFER ||
                    b.kind == A830_AIR_BIND_VISIBLE_FN_TABLE) && bufCls) {
            const BOOL isConst = (b.kind == A830_AIR_BIND_BUFFER_CONSTANT || b.address_space == 2u) ? YES : NO;
            const NSUInteger sz = b.buffer_size ? b.buffer_size : b.type_size;
            const NSUInteger align = (sz >= 16u) ? 16u : ((sz >= 4u) ? 4u : 1u);
            obj = [[bufCls alloc] initWithName:name
                                          type:MTLBindingTypeBuffer
                                        access:access
                                      isActive:YES
                                 locationIndex:b.metal_index
                                     arraySize:1u
                                      dataType:MTLDataTypeNone
                                   pixelFormat:0u
                                       aluType:0u
                              isConstantBuffer:isConst
                                      dataSize:sz
                                     alignment:align];
        } else if (b.kind == A830_AIR_BIND_BUFFER_THREADGROUP && tgCls) {
            const NSUInteger sz = b.buffer_size ? b.buffer_size : b.type_size;
            obj = [[tgCls alloc] initWithName:name
                                         type:MTLBindingTypeThreadgroupMemory
                                       access:1u
                                     isActive:YES
                                locationIndex:b.metal_index
                                    arraySize:1u
                                     dataType:MTLDataTypeNone
                                     dataSize:sz
                                    alignment:16u];
        } else if ((b.kind == A830_AIR_BIND_SAMPLER || b.kind == A830_AIR_BIND_IMAGEBLOCK) && bndCls) {
            const NSUInteger btype = (b.kind == A830_AIR_BIND_SAMPLER) ? MTLBindingTypeSampler : 17u /* Imageblock */;
            obj = [[bndCls alloc] initWithName:name
                                          type:btype
                                        access:access
                                         index:b.metal_index
                                        active:YES
                                   arrayLength:1u];
        }
        if (obj) {
            if ([obj respondsToSelector:@selector(setIsArgument:)]) {
                [obj setIsArgument:YES];
            }
            [arr addObject:obj];
        }
    }
    return arr;
}

@implementation A830DirectMetalComputePipeline

+ (void)initialize {
    if (self == [A830DirectMetalComputePipeline class]) {
        attachProtocolIfPresent(self, "MTLComputePipelineState");
        attachProtocolIfPresent(self, "MTLComputePipelineStateSPI");
    }
}

- (void)dealloc {
    a830FreeBo(_conn, _ctxHandle, _shaderBo);
    a830FreeBo(_conn, _ctxHandle, _pm4Bo);
    a830FreeBo(_conn, _ctxHandle, _pvtBo);
}

- (id<MTLDevice>)device { return reinterpret_cast<id<MTLDevice>>(_device); }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return _maxTotalThreadsPerThreadgroup; }
- (NSUInteger)threadExecutionWidth { return _usesSimdgroupMatrix ? 32 : 64; } // Adreno 830 native wave64 (virtual 32-lane for simdgroup_matrix)
- (NSUInteger)staticThreadgroupMemoryLength { return _sharedBytes; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)dims {
    if (_imageblockDataSize == 0u) return 0;
    const NSUInteger w = dims.width ? dims.width : 1;
    const NSUInteger h = dims.height ? dims.height : 1;
    return ((w * h * static_cast<NSUInteger>(_imageblockDataSize)) + 15u) & ~static_cast<NSUInteger>(15u);
}
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (NSUInteger)uniqueIdentifier { return 0; }
- (NSUInteger)resourceIndex { return 0; }
@end

@implementation A830DirectMetalRenderPipeline

+ (void)initialize {
    if (self == [A830DirectMetalRenderPipeline class]) {
        attachProtocolIfPresent(self, "MTLRenderPipelineState");
        attachProtocolIfPresent(self, "MTLRenderPipelineStateSPI");
    }
}

- (void)dealloc {
    a830FreeBo(_conn, _ctxHandle, _vsBo);
    a830FreeBo(_conn, _ctxHandle, _fsBo);
    a830FreeBo(_conn, _ctxHandle, _vsPvtBo);
    a830FreeBo(_conn, _ctxHandle, _fsPvtBo);
    a830FreeBo(_conn, _ctxHandle, _pm4Bo);
}

- (id<MTLDevice>)device { return reinterpret_cast<id<MTLDevice>>(_device); }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 1024; }
- (BOOL)threadgroupSizeMatchesTileSize { return NO; }
- (NSUInteger)imageblockSampleLength { return 0; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)dims { (void)dims; return 0; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (id)newVertexShaderDebugInfo { return nil; }
- (id)newFragmentShaderDebugInfo { return nil; }
- (NSUInteger)uniqueIdentifier { return 0; }
- (NSUInteger)resourceIndex { return 0; }
@end

@implementation A830DirectMetalDevice (ComputePipeline)

- (id<MTLComputePipelineState>)a830NewComputePipelineWithFunction:(id<MTLFunction>)computeFunction
                                                  linkedFunctions:(id)linkedFunctions
                                                          options:(MTLPipelineOption)options
                                                       reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                            error:(NSError **)error {
    (void)options;
    if (reflection) *reflection = nil;
    if (!computeFunction || !_airCompilerPoolReady || !_boConn) {
        if (error) {
            *error = [NSError errorWithDomain:@"A830DirectMetal" code:1
                                     userInfo:@{NSLocalizedDescriptionKey: @"Missing computeFunction, Gen8 nm_air compiler pool, or A830DirectService"}];
        }
        return nil;
    }

    const BOOL isStitchedEntry = [computeFunction isKindOfClass:[A830DirectMetalStitchedFunction class]];
    NSData *bc = nil;
    std::string csEntryName, csPubName;
    const A830AirFuncConstValue *csFcs = nullptr;
    uint32_t csFcCount = 0u;
    if (!isStitchedEntry) {
        a830ExtractFunctionCompileInputs(computeFunction, &bc, csEntryName, csPubName, &csFcs, &csFcCount);
    } else if (computeFunction.name) {
        csEntryName = [computeFunction.name UTF8String];
        csPubName = csEntryName;
    }
    if (!isStitchedEntry && (!bc || bc.length < 4)) {
        a830LogDiagOnce("[A830DirectMetal] CS missing bitcode fn=%s cls=%s",
                    csPubName.empty() ? "(null)" : csPubName.c_str(),
                    class_getName(object_getClass(computeFunction)));
        if (error) {
            *error = [NSError errorWithDomain:@"A830DirectMetal" code:2
                                     userInfo:@{NSLocalizedDescriptionKey: @"MTLFunction returned no AIR bitcodeData"}];
        }
        return nil;
    }

    A830AirCompiledShader compiled{};
    int cacheHit = 0;
    {
        A830LinkedCompileStorage linkedStore{};
        A830AirCompileRequest req{};
        if (bc && bc.length >= 4) {
            req.bitcode_bytes = reinterpret_cast<const uint8_t *>(bc.bytes);
            req.bitcode_size  = bc.length;
        }
        req.function_name       = csEntryName.empty() ? nullptr : csEntryName.c_str();
        req.flags               = A830_AIR_FLAG_ALLOW_FP16 | A830_AIR_FLAG_BINDLESS | A830_AIR_FLAG_TEX_MIP_TABLE;
        req.func_constants      = csFcs;
        req.func_constant_count = csFcCount;
        a830PopulateLinkedAndStitched(linkedFunctions, computeFunction, linkedStore, req);

        const A830AirStatus st = a830CompileAirPooled(self, &req, &compiled, &cacheHit);
        if (st != A830_AIR_OK || !compiled.ir3_bytes || compiled.ir3_byte_count == 0u) {
            NSString *detail = a830SafeNSString(compiled.error_detail_utf8, @"a830CompileAirPooled failed");
            a830LogDiagOnce("[A830DirectMetal] CS compile FAIL fn=%s entry=%s cls=%s st=%d fc=%u bc=%lu: %s",
                        csPubName.empty() ? "(null)" : csPubName.c_str(),
                        csEntryName.empty() ? "(null)" : csEntryName.c_str(),
                        class_getName(object_getClass(computeFunction)),
                        static_cast<int>(st), csFcCount,
                        static_cast<unsigned long>(bc ? bc.length : 0u),
                        compiled.error_detail_utf8 ? compiled.error_detail_utf8 : "a830CompileAirPooled failed");
            a830_air_shader_free(&compiled);
            if (error) {
                *error = [NSError errorWithDomain:@"A830DirectMetal" code:static_cast<NSInteger>(st)
                                         userInfo:@{NSLocalizedDescriptionKey: detail}];
            }
            return nil;
        }
    }

    // Gen8 errata verification gate (single wave64, <= 32 KiB SLM, <= 511 constlen)
    {
        A830AirGen8ShaderDesc edesc{};
        edesc.chip_id                       = A830_AIR_CHIP_ADRENO_830;
        edesc.double_threadsize             = (compiled.reflection.flags & A830_AIR_REFL_DOUBLE_THREADSIZE) ? 1u : 0u;
        edesc.wave_size                     = compiled.reflection.subgroup_size ? compiled.reflection.subgroup_size : 64u;
        edesc.shared_size_bytes             = compiled.reflection.shared_size_bytes;
        edesc.addr_delay_slots              = A830_AIR_GEN8_MIN_ADDR_DELAY_SLOTS;
        edesc.dpacc_delay_slots             = A830_AIR_GEN8_MIN_DPACC_DELAY_SLOTS;
        edesc.delay_alu_to_alu              = A830_AIR_GEN8_ALU_TO_ALU_DELAY;
        edesc.delay_non_alu                 = A830_AIR_GEN8_NON_ALU_DELAY;
        edesc.delay_cat3_src2_read          = A830_AIR_GEN8_CAT3_SRC2_READ;
        edesc.has_cat4_rpt                  = 0u;
        edesc.has_efu_ops                   = 0u;
        edesc.uses_gen8_efu                 = 1u;
        edesc.uses_non_bindless_ldc         = 0u;
        edesc.constlen_vec4s                = compiled.reflection.constlen_vec4s;
        edesc.uses_cubemap                  = 0u;
        edesc.cube_coord_sanitized          = 1u;
        edesc.has_fp16_deriv                = 0u;
        edesc.ssbo_max_bytes                = 0ULL;
        edesc.ssbo_desc_dw4_to_15_zero      = 1u;
        char errBuf[256]{};
        if (a830_air_gen8_verify_shader_errata(&edesc, errBuf, sizeof(errBuf)) != 0) {
            NSString *detail = a830SafeNSString(errBuf, @"Gen8 errata verification failed");
            a830LogDiagOnce("[A830DirectMetal] CS errata FAIL fn=%s: %s",
                        csPubName.empty() ? "(null)" : csPubName.c_str(), errBuf);
            a830_air_shader_free(&compiled);
            if (error) {
                *error = [NSError errorWithDomain:@"A830DirectMetal" code:3
                                         userInfo:@{NSLocalizedDescriptionKey: detail}];
            }
            return nil;
        }
    }

    MTLComputePipelineDescriptor *desc = [MTLComputePipelineDescriptor new];
    desc.computeFunction = [computeFunction isKindOfClass:[A830DirectMetalSpecializedFunction class]]
                               ? reinterpret_cast<A830DirectMetalSpecializedFunction *>(computeFunction)->_baseFunction
                               : computeFunction;
    A830DirectMetalComputePipeline *pso =
        [[A830DirectMetalComputePipeline alloc] initWithDevice:reinterpret_cast<id<MTLDevice>>(self)
                                       pipelineStateDescriptor:desc];
    if (!pso) {
        a830_air_shader_free(&compiled);
        return nil;
    }
    const A830AirReflection &r = compiled.reflection;
    // Adreno 830 occupancy: wave64 register budget (96 regs * 2 waves per reg file half).
    const uint32_t fReg = (r.max_full_reg >= 0) ? static_cast<uint32_t>(r.max_full_reg + 1) : 0u;
    const uint32_t hReg = (r.max_half_reg >= 0) ? static_cast<uint32_t>(r.max_half_reg + 1) : 0u;
    const bool merged   = (r.flags & A830_AIR_REFL_MERGED_REGS) != 0u;
    const uint32_t rRegs = merged ? fReg : (fReg + ((hReg + 1u) >> 1));
    const uint32_t wReg  = rRegs ? ((96u / rRegs) * 2u) : 16u;
    const uint32_t wBranch = r.branchstack ? (512u / r.branchstack) : 16u;
    const uint32_t wCapReg = (wReg < 16u) ? wReg : 16u;
    const uint32_t wCapBr  = (wBranch < 16u) ? wBranch : 16u;
    const uint32_t wCalc   = (wCapReg < wCapBr) ? wCapReg : wCapBr;
    const uint32_t w       = (r.max_waves > 0u && r.max_waves < wCalc) ? r.max_waves : wCalc;
    if (w == 0u) {
        a830LogDiagOnce("[A830DirectMetal] CS zero occupancy waves fn=%s freg=%d hreg=%d branch=%u max_waves=%u",
                        csPubName.empty() ? "(null)" : csPubName.c_str(),
                        r.max_full_reg, r.max_half_reg, r.branchstack, r.max_waves);
        a830_air_shader_free(&compiled);
        if (error) {
            *error = [NSError errorWithDomain:@"A830DirectMetal" code:3
                                     userInfo:@{NSLocalizedDescriptionKey: @"Compute kernel has zero wave occupancy"}];
        }
        return nil;
    }
    uint32_t maxTg = (w >= 2u) ? ((w >> 1) * 128u) : 64u;
    if (maxTg > 1024u) maxTg = 1024u;
    pso->_maxWaves                       = w;
    pso->_maxTotalThreadsPerThreadgroup  = static_cast<NSUInteger>(maxTg);
    pso->_device                 = self;
    pso->_conn                   = _boConn;
    pso->_ctxHandle              = _boCtxHandle;
    pso->_kernelName             = computeFunction.name;
    pso->_sharedBytes            = r.shared_size_bytes;
    pso->_csNumWorkgroupsConstId = r.cs_num_workgroups_constid;
    pso->_csWgSizeConstId        = r.cs_wgsize_constid;
    pso->_constsUboIdx           = r.consts_ubo_idx;
    pso->_constantDataOffset     = r.constant_data_offset;
    pso->_constantDataSize       = r.constant_data_size;
    pso->_immConstOffsetVec4     = r.imm_const_offset_vec4;
    pso->_usesBindless           = (r.flags & A830_AIR_REFL_USES_BINDLESS) ? YES : NO;
    pso->_cacheHit               = (cacheHit != 0) ? YES : NO;
    if (r.imm_words && r.imm_word_count > 0u) {
        pso->_immWords.assign(r.imm_words, r.imm_words + r.imm_word_count);
    }
    pso->_bufSlotMask = 0u;
    pso->_maxBufSlot  = 0u;
    pso->_maxDescSlot = 0u;
    pso->_imageblockDataSize = 0u;
    pso->_usesVaTable = NO;
    if (r.bindings && r.binding_count > 0u) {
        if (!a830ValidateTexMipTableBindings(r.bindings, r.binding_count, 0u, "CS",
                                             csPubName.empty() ? "(null)" : csPubName.c_str(), error)) {
            a830_air_shader_free(&compiled);
            return nil;
        }
        pso->_bindings.assign(r.bindings, r.bindings + r.binding_count);
        for (const auto &b : pso->_bindings) {
            if (b.kind == A830_AIR_BIND_IMAGEBLOCK) {
                pso->_imageblockDataSize = b.type_size ? b.type_size : b.buffer_size;
                pso->_usesVaTable = YES;
            } else if (b.kind == A830_AIR_BIND_BUFFER_CONSTANT && b.metal_index == 31u &&
                       std::strcmp(b.name, "__nm_buf_va_table") == 0) {
                pso->_usesVaTable = YES;
            }
            if (b.kind == A830_AIR_BIND_BUFFER_THREADGROUP && b.metal_index < 32u) {
                bool dup = false;
                for (uint32_t prev : pso->_dynTgIndices) {
                    if (prev == b.metal_index) { dup = true; break; }
                }
                if (!dup) pso->_dynTgIndices.push_back(b.metal_index);
            }
            if (b.metal_index < 32u) {
                pso->_bufSlotMask |= (1u << b.metal_index);
                if (b.metal_index + 1u > pso->_maxBufSlot) pso->_maxBufSlot = b.metal_index + 1u;
            }
            if (b.desc_set == 0u) {
                const uint32_t lastSlot = (b.kind == A830_AIR_BIND_TEX_MIP_TABLE)
                    ? (b.desc_slot + b.buffer_size - 1u)
                    : b.desc_slot;
                if (lastSlot > pso->_maxDescSlot) pso->_maxDescSlot = lastSlot;
            }
        }
    }
    if (r.inline_samplers && r.inline_sampler_count > 0u) {
        pso->_prebakedSamplers.reserve(r.inline_sampler_count);
        for (uint32_t i = 0u; i < r.inline_sampler_count; ++i) {
            const A830AirInlineSamplerInfo &is = r.inline_samplers[i];
            A830PrebakedInlineSampler ps{};
            ps.descSlot = is.desc_slot;
            if (!a830BakeInlineSamplerDesc(is, ps.hwDesc)) {
                a830_air_shader_free(&compiled);
                if (error) {
                    *error = [NSError errorWithDomain:@"A830DirectMetal" code:3
                                             userInfo:@{NSLocalizedDescriptionKey: @"Failed to pack inline sampler descriptor"}];
                }
                return nil;
            }
            if (is.desc_set == 0u) {
                pso->_prebakedSamplers.push_back(ps);
                if (is.desc_slot > pso->_maxDescSlot) {
                    pso->_maxDescSlot = is.desc_slot;
                }
            }
        }
    }

    // Upload 128B-aligned Adreno 830v2 Gen8 ISA into GPU BO
    if (!a830AllocBo(_boConn, _boCtxHandle, compiled.ir3_byte_count, A830_BO_CPU_MAP, pso->_shaderBo) ||
        !a830AllocBo(_boConn, _boCtxHandle, 4096ULL, A830_BO_CPU_MAP | A830_BO_IB1, pso->_pm4Bo)) {
        a830LogDiagOnce("[A830DirectMetal] CS BO alloc FAIL fn=%s ir3=%zu",
                    csPubName.empty() ? "(null)" : csPubName.c_str(), compiled.ir3_byte_count);
        a830_air_shader_free(&compiled);
        if (error) {
            *error = [NSError errorWithDomain:@"A830DirectMetal" code:4
                                     userInfo:@{NSLocalizedDescriptionKey: @"Failed to allocate GPU BO for compute pipeline"}];
        }
        return nil;
    }
    std::memcpy(pso->_shaderBo.cpuPtr, compiled.ir3_bytes, compiled.ir3_byte_count);

    a830::gen8::ComputePipelineHwDesc hw{};
    hw.shaderIova         = pso->_shaderBo.iova;
    hw.instrlenBlocks     = r.instrlen_blocks;
    hw.constlenVec4s      = r.constlen_vec4s;
    hw.maxFullReg         = static_cast<uint32_t>(r.max_full_reg);
    hw.maxHalfReg         = static_cast<uint32_t>(r.max_half_reg);
    hw.branchstack        = r.branchstack;
    hw.sharedBytes        = r.shared_size_bytes;
    hw.localIdRegId       = r.cs_local_id_regid;
    hw.wgIdRegId          = r.cs_wgid_constid;
    hw.wgSizeConstId      = a830::gen8::kInvalidRegId; // Driver params uploaded to ST6_CONSTANTS
    hw.wgOffsetConstId    = a830::gen8::kInvalidRegId;
    hw.linearLocalIdRegId = a830::gen8::kInvalidRegId;
    hw.bindlessMask       = pso->_usesBindless ? 0xFu : 0u;
    hw.nSamp              = r.num_samp;
    hw.nUav               = r.num_uavs;
    hw.earlyPreamble      = (r.flags & A830_AIR_REFL_EARLY_PREAMBLE) != 0u;
    hw.mergedRegs         = (r.flags & A830_AIR_REFL_MERGED_REGS) != 0u;
    hw.pvtMemPerWave      = (r.flags & A830_AIR_REFL_PVTMEM_PER_WAVE) != 0u;
    hw.forceLinearDisp    = (r.flags & A830_AIR_REFL_CS_FORCE_LINEAR) != 0u;
    hw.roundRobinMode     = (r.flags & A830_AIR_REFL_CS_ROUND_ROBIN) != 0u;
    pso->_usesSimdgroupMatrix = (r.flags & A830_AIR_REFL_USES_SIMDGROUP_MATRIX) != 0u;
    if (r.pvtmem_size_bytes > 0u) {
        uint64_t pf = (static_cast<uint64_t>(r.pvtmem_size_bytes) + 511ULL) & ~511ULL;
        uint64_t p2 = 512ULL;
        while (p2 < pf && p2 < (1ULL << 20)) p2 <<= 1u;
        const uint64_t slots = hw.pvtMemPerWave ? 8192ULL : 4096ULL;
        const uint64_t perSp = ((p2 * slots) + 4095ULL) & ~4095ULL;
        const uint64_t totBo = perSp * 6ULL; // Adreno 830 has 6 SPs!
        if (a830AllocBo(_boConn, _boCtxHandle, totBo, 0u, pso->_pvtBo)) {
            hw.pvtMemIova     = pso->_pvtBo.iova;
            hw.pvtMemPerFiber = static_cast<uint32_t>(p2);
            hw.pvtMemPerSp    = static_cast<uint32_t>(perSp);
        }
    }
    pso->_hwDesc = hw;

    // Pre-bake SP_CS_* static PM4 state block once into pso->_pm4Bo!
    a830::pm4::Pm4Writer pw(reinterpret_cast<uint32_t *>(pso->_pm4Bo.cpuPtr), 1024u);
    a830::gen8::emitA830ComputePipeline(pw, hw);
    pso->_pm4Dwords = pw.dwordsWritten();
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    if (reflection) {
        NSArray *bindings = a830BuildReflectionBindings(compiled.reflection);
        *reflection = [[A830DirectMetalComputeReflection alloc] initWithBindings:bindings];
        if (a830DebugQcEnabledForStat(_primaryQueue ? a830QueueStat(_primaryQueue) : nullptr) &&
            (!*reflection || bindings.count == 0)) {
            a830LogDiag("[A830DirectMetal] CS refl diag: fn=%s r.bind=%u built=%lu refl=%p",
                    computeFunction.name ? [computeFunction.name UTF8String] : "(null)",
                    compiled.reflection.binding_count, (unsigned long)bindings.count, (__bridge void *)(*reflection));
        }
    }

    a830_air_shader_free(&compiled);
    return reinterpret_cast<id<MTLComputePipelineState>>(pso);
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)fn
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                             error:(NSError **)error {
    return [self a830NewComputePipelineWithFunction:fn linkedFunctions:nil options:options reflection:reflection error:error];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)fn error:(NSError **)error {
    return [self a830NewComputePipelineWithFunction:fn linkedFunctions:nil options:MTLPipelineOptionNone reflection:nil error:error];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc
                                                             options:(MTLPipelineOption)options
                                                          reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                               error:(NSError **)error {
    id linked = (desc && [desc respondsToSelector:@selector(linkedFunctions)]) ? desc.linkedFunctions : nil;
    return [self a830NewComputePipelineWithFunction:desc.computeFunction linkedFunctions:linked options:options reflection:reflection error:error];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc error:(NSError **)error {
    id linked = (desc && [desc respondsToSelector:@selector(linkedFunctions)]) ? desc.linkedFunctions : nil;
    return [self a830NewComputePipelineWithFunction:desc.computeFunction linkedFunctions:linked options:MTLPipelineOptionNone reflection:nil error:error];
}

- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)fn
                          completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler {
    dispatch_async(a830AsyncPsoQueue(), ^{
        @autoreleasepool {
            NSError *err = nil;
            id<MTLComputePipelineState> pso = [self newComputePipelineStateWithFunction:fn error:&err];
            if (handler) handler(pso, err);
        }
    });
}

- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)fn
                                    options:(MTLPipelineOption)options
                          completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler {
    dispatch_async(a830AsyncPsoQueue(), ^{
        @autoreleasepool {
            NSError *err = nil;
            MTLAutoreleasedComputePipelineReflection refl = nil;
            id<MTLComputePipelineState> pso = [self newComputePipelineStateWithFunction:fn options:options reflection:&refl error:&err];
            if (handler) handler(pso, refl, err);
        }
    });
}

- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc
                            completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler {
    MTLComputePipelineDescriptor *descCopy = [desc copy];
    dispatch_async(a830AsyncPsoQueue(), ^{
        @autoreleasepool {
            NSError *err = nil;
            id<MTLComputePipelineState> pso = [self newComputePipelineStateWithDescriptor:descCopy error:&err];
            if (handler) handler(pso, err);
        }
    });
}

- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc
                                      options:(MTLPipelineOption)options
                            completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler {
    MTLComputePipelineDescriptor *descCopy = [desc copy];
    dispatch_async(a830AsyncPsoQueue(), ^{
        @autoreleasepool {
            NSError *err = nil;
            MTLAutoreleasedComputePipelineReflection refl = nil;
            id<MTLComputePipelineState> pso = [self newComputePipelineStateWithDescriptor:descCopy options:options reflection:&refl error:&err];
            if (handler) handler(pso, refl, err);
        }
    });
}

@end

@implementation A830DirectMetalDevice (RenderPipeline)

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection
                                                             error:(NSError **)error {
    (void)options;
    if (reflection) *reflection = nil;
    if (!desc) return nil;

    A830AirCompiledShader vsShader{};
    A830AirCompiledShader fsShader{};
    int vsCacheHit = 0;
    int fsCacheHit = 0;
    bool hasVs = false;
    bool hasFs = false;
    A830AirVsFsLinkage linkage{};

    id<MTLFunction> vsFn = desc.vertexFunction;
    id<MTLFunction> fsFn = desc.fragmentFunction;
    NSData *vsBc = nil;
    NSData *fsBc = nil;
    std::string vsEntryName, vsPubName, fsEntryName, fsPubName;
    const A830AirFuncConstValue *vsFcs = nullptr, *fsFcs = nullptr;
    uint32_t vsFcCount = 0u, fsFcCount = 0u;
    if (vsFn) a830ExtractFunctionCompileInputs(vsFn, &vsBc, vsEntryName, vsPubName, &vsFcs, &vsFcCount);
    if (fsFn) a830ExtractFunctionCompileInputs(fsFn, &fsBc, fsEntryName, fsPubName, &fsFcs, &fsFcCount);

    if ((vsBc && vsBc.length >= 4) || (fsBc && fsBc.length >= 4)) {
        if (!_airCompilerPoolReady) {
            if (error) {
                *error = [NSError errorWithDomain:@"A830DirectMetal" code:1
                                         userInfo:@{NSLocalizedDescriptionKey: @"Gen8 nm_air compiler pool unavailable"}];
            }
            return nil;
        }
        const bool wantVs = (vsBc && vsBc.length >= 4);
        const bool wantFs = (fsBc && fsBc.length >= 4);
        A830LinkedCompileStorage vsLinkedStore{};
        A830LinkedCompileStorage fsLinkedStore{};
        A830AirCompileRequest vsReq{};
        A830AirCompileRequest fsReq{};
        const uint32_t msaaSampleCount = static_cast<uint32_t>(desc.rasterSampleCount ? desc.rasterSampleCount : 1);
        uint32_t msaaCompileFlags = 0u;
        if (msaaSampleCount == 2u) {
            msaaCompileFlags = A830_AIR_FLAG_RASTER_SAMPLES_2;
        } else if (msaaSampleCount >= 4u) {
            msaaCompileFlags = A830_AIR_FLAG_RASTER_SAMPLES_4;
        } else {
            msaaCompileFlags = A830_AIR_FLAG_SINGLE_SAMPLE;
        }
        if (wantVs) {
            vsReq.bitcode_bytes       = reinterpret_cast<const uint8_t *>(vsBc.bytes);
            vsReq.bitcode_size        = vsBc.length;
            vsReq.function_name       = vsEntryName.empty() ? nullptr : vsEntryName.c_str();
            vsReq.flags               = A830_AIR_FLAG_ALLOW_FP16 | A830_AIR_FLAG_BINDLESS | A830_AIR_FLAG_TEX_MIP_TABLE | msaaCompileFlags;
            vsReq.func_constants      = vsFcs;
            vsReq.func_constant_count = vsFcCount;
            id vsLinked = [desc respondsToSelector:@selector(vertexLinkedFunctions)] ? desc.vertexLinkedFunctions : nil;
            a830PopulateLinkedAndStitched(vsLinked, vsFn, vsLinkedStore, vsReq);
        }
        if (wantFs) {
            fsReq.bitcode_bytes       = reinterpret_cast<const uint8_t *>(fsBc.bytes);
            fsReq.bitcode_size        = fsBc.length;
            fsReq.function_name       = fsEntryName.empty() ? nullptr : fsEntryName.c_str();
            fsReq.flags               = A830_AIR_FLAG_ALLOW_FP16 | A830_AIR_FLAG_BINDLESS | A830_AIR_FLAG_FS_DESC_SET_1 | A830_AIR_FLAG_TEX_MIP_TABLE | msaaCompileFlags;
            fsReq.func_constants      = fsFcs;
            fsReq.func_constant_count = fsFcCount;
            id fsLinked = [desc respondsToSelector:@selector(fragmentLinkedFunctions)] ? desc.fragmentLinkedFunctions : nil;
            a830PopulateLinkedAndStitched(fsLinked, fsFn, fsLinkedStore, fsReq);
        }

        A830AirStatus vsSt = A830_AIR_OK;
        __block A830AirStatus fsSt = A830_AIR_OK;
        if (wantVs && wantFs && _airCompilerPool.maxWorkers() > 1u) {
            // Deadlock-free concurrent VS || FS compilation across AirCompilerPool slots
            dispatch_group_t grp = dispatch_group_create();
            A830AirCompileRequest *fsReqPtr = &fsReq;
            A830AirCompiledShader *fsShaderPtr = &fsShader;
            int *fsHitPtr = &fsCacheHit;
            dispatch_group_async(grp, a830AirCompileQueue(), ^{
                @autoreleasepool {
                    fsSt = a830CompileAirPooled(self, fsReqPtr, fsShaderPtr, fsHitPtr);
                }
            });
            vsSt = a830CompileAirPooled(self, &vsReq, &vsShader, &vsCacheHit);
            dispatch_group_wait(grp, DISPATCH_TIME_FOREVER);
        } else {
            if (wantVs) vsSt = a830CompileAirPooled(self, &vsReq, &vsShader, &vsCacheHit);
            if (wantFs && (!wantVs || vsSt == A830_AIR_OK)) {
                fsSt = a830CompileAirPooled(self, &fsReq, &fsShader, &fsCacheHit);
            }
        }

        if (wantVs) {
            if (vsSt != A830_AIR_OK || !vsShader.ir3_bytes || vsShader.ir3_byte_count == 0u) {
                NSString *detail = a830SafeNSString(vsShader.error_detail_utf8, @"VS a830CompileAirPooled failed");
                a830LogDiagOnce("[A830DirectMetal] VS compile FAIL fn=%s entry=%s st=%d fc=%u: %s",
                            vsPubName.empty() ? "(null)" : vsPubName.c_str(),
                            vsEntryName.empty() ? "(null)" : vsEntryName.c_str(),
                            static_cast<int>(vsSt), vsFcCount,
                            vsShader.error_detail_utf8 ? vsShader.error_detail_utf8 : "VS a830CompileAirPooled failed");
                a830_air_shader_free(&vsShader);
                a830_air_shader_free(&fsShader);
                if (error) {
                    *error = [NSError errorWithDomain:@"A830DirectMetal" code:static_cast<NSInteger>(vsSt)
                                             userInfo:@{NSLocalizedDescriptionKey: detail}];
                }
                return nil;
            }
            hasVs = true;
        }
        if (wantFs) {
            if (fsSt != A830_AIR_OK || !fsShader.ir3_bytes || fsShader.ir3_byte_count == 0u) {
                NSString *detail = a830SafeNSString(fsShader.error_detail_utf8, @"FS a830CompileAirPooled failed");
                a830LogDiagOnce("[A830DirectMetal] FS compile FAIL fn=%s entry=%s st=%d fc=%u: %s",
                            fsPubName.empty() ? "(null)" : fsPubName.c_str(),
                            fsEntryName.empty() ? "(null)" : fsEntryName.c_str(),
                            static_cast<int>(fsSt), fsFcCount,
                            fsShader.error_detail_utf8 ? fsShader.error_detail_utf8 : "FS a830CompileAirPooled failed");
                a830_air_shader_free(&vsShader);
                a830_air_shader_free(&fsShader);
                if (error) {
                    *error = [NSError errorWithDomain:@"A830DirectMetal" code:static_cast<NSInteger>(fsSt)
                                             userInfo:@{NSLocalizedDescriptionKey: detail}];
                }
                return nil;
            }
            hasFs = true;
        }
        if (hasVs) {
            const A830AirStatus lst = a830_air_link_vs_fs(
                &vsShader.reflection, hasFs ? &fsShader.reflection : nullptr, &linkage);
            if (lst != A830_AIR_OK) {
                a830NoteErrorOnce("vs-fs-link", static_cast<NSInteger>(lst),
                                  "VS+FS link FAIL vs=%s fs=%s st=%d",
                                  vsFn.name ? [vsFn.name UTF8String] : "(null)",
                                  fsFn.name ? [fsFn.name UTF8String] : "(null)",
                                  static_cast<int>(lst));
                a830_air_shader_free(&vsShader);
                a830_air_shader_free(&fsShader);
                if (error) {
                    *error = [NSError errorWithDomain:@"A830DirectMetal" code:static_cast<NSInteger>(lst)
                                             userInfo:@{NSLocalizedDescriptionKey: @"nm_air_link_vs_fs failed"}];
                }
                return nil;
            }
        }
    }

    MTLRenderPipelineDescriptor *baseDesc = desc;
    if ((vsFn && [vsFn isKindOfClass:[A830DirectMetalSpecializedFunction class]]) ||
        (fsFn && [fsFn isKindOfClass:[A830DirectMetalSpecializedFunction class]])) {
        baseDesc = [desc copy];
        if (vsFn && [vsFn isKindOfClass:[A830DirectMetalSpecializedFunction class]]) {
            baseDesc.vertexFunction = reinterpret_cast<A830DirectMetalSpecializedFunction *>(vsFn)->_baseFunction;
        }
        if (fsFn && [fsFn isKindOfClass:[A830DirectMetalSpecializedFunction class]]) {
            baseDesc.fragmentFunction = reinterpret_cast<A830DirectMetalSpecializedFunction *>(fsFn)->_baseFunction;
        }
    }
    A830DirectMetalRenderPipeline *pso =
        [[A830DirectMetalRenderPipeline alloc] initWithDevice:reinterpret_cast<id<MTLDevice>>(self)
                                      pipelineStateDescriptor:baseDesc];
    if (!pso) {
        a830_air_shader_free(&vsShader);
        a830_air_shader_free(&fsShader);
        return nil;
    }
    pso->_device     = self;
    pso->_conn       = _boConn;
    pso->_ctxHandle  = _boCtxHandle;
    pso->_linkage    = linkage;
    pso->_vsCacheHit = vsCacheHit ? YES : NO;
    pso->_fsCacheHit = fsCacheHit ? YES : NO;
    pso->_vsConstsUboIdx = -1;
    pso->_fsConstsUboIdx = -1;
    pso->_vsName     = vsFn.name;
    pso->_fsName     = fsFn.name;

    if (hasVs && vsShader.reflection.bindings && vsShader.reflection.binding_count > 0u &&
        !a830ValidateTexMipTableBindings(vsShader.reflection.bindings, vsShader.reflection.binding_count, 0u,
                                         "VS", vsFn.name ? [vsFn.name UTF8String] : "(null)", error)) {
        a830_air_shader_free(&vsShader);
        a830_air_shader_free(&fsShader);
        return nil;
    }
    if (hasFs && fsShader.reflection.bindings && fsShader.reflection.binding_count > 0u &&
        !a830ValidateTexMipTableBindings(fsShader.reflection.bindings, fsShader.reflection.binding_count, 1u,
                                         "FS", fsFn.name ? [fsFn.name UTF8String] : "(null)", error)) {
        a830_air_shader_free(&vsShader);
        a830_air_shader_free(&fsShader);
        return nil;
    }

    if (_boConn && _boCtxHandle) {
        A830FsPrefetchPayload fsPrefetch{};
        const A830FsPrefetchPayload *fsPrefetchPtr = nullptr;
        uint64_t bsIova = 0ULL;
        uint32_t vfdAttrInputIdx[16]{};
        bool vfdAttrBsOk = true;
        uint64_t bsPvtVa = 0ULL;
        uint32_t bsPvtPerItem = 0u;
        uint32_t bsPvtTotal = 0u;
        const bool bsPvtCompatible =
            !(vsShader.reflection.pvtmem_size_bytes > 0u &&
              vsShader.reflection.bs_pvtmem_size_bytes > 0u &&
              (((vsShader.reflection.flags & A830_AIR_REFL_PVTMEM_PER_WAVE) != 0u) !=
               ((vsShader.reflection.bs_flags & (1u << 2)) != 0u)));
        bool wantBs = hasVs &&
            vsShader.bs_binary != nullptr && vsShader.bs_binary_bytes > 0u &&
            !(vsShader.reflection.flags & A830_AIR_REFL_VS_WRITES_MEM) &&
            ((vsShader.reflection.bs_flags & (1u << 4)) != 0u) &&
            bsPvtCompatible;
        const uint64_t bsOff = (vsShader.ir3_byte_count + 127ULL) & ~127ULL;
        const uint64_t bsAlignedBytes = (vsShader.bs_binary_bytes + 127ULL) & ~127ULL;
        const uint64_t vsAllocBytes = wantBs ? (bsOff + bsAlignedBytes) : vsShader.ir3_byte_count;
        if (hasVs && a830AllocBo(_boConn, _boCtxHandle, vsAllocBytes, A830_BO_CPU_MAP, pso->_vsBo)) {
            uint8_t *vsCpu = reinterpret_cast<uint8_t *>(pso->_vsBo.cpuPtr);
            std::memcpy(vsCpu, vsShader.ir3_bytes, vsShader.ir3_byte_count);
            if (wantBs) {
                if (bsOff > vsShader.ir3_byte_count) {
                    std::memset(vsCpu + vsShader.ir3_byte_count, 0, bsOff - vsShader.ir3_byte_count);
                }
                std::memcpy(vsCpu + bsOff, vsShader.bs_binary, vsShader.bs_binary_bytes);
                if (bsAlignedBytes > vsShader.bs_binary_bytes) {
                    std::memset(vsCpu + bsOff + vsShader.bs_binary_bytes, 0, bsAlignedBytes - vsShader.bs_binary_bytes);
                }
                bsIova = pso->_vsBo.iova + bsOff;
            }
            pso->_vsIr3Bytes = static_cast<uint32_t>(vsShader.ir3_byte_count);
            const auto &vr = vsShader.reflection;
            pso->_vsConstsUboIdx    = vr.consts_ubo_idx;
            pso->_vsConstDataOffset = vr.constant_data_offset;
            pso->_vsConstDataSize   = vr.constant_data_size;
            pso->_vsImmOffsetVec4   = vr.imm_const_offset_vec4;
            if (vr.imm_words && vr.imm_word_count > 0u) {
                pso->_vsImmWords.assign(vr.imm_words, vr.imm_words + vr.imm_word_count);
            }
            if (vr.bindings && vr.binding_count > 0u) {
                pso->_vsBindings.assign(vr.bindings, vr.bindings + vr.binding_count);
                for (const auto &b : pso->_vsBindings) {
                    if (b.kind == A830_AIR_BIND_FRAMEBUFFER_FETCH || b.desc_set != 0u) continue;
                    pso->_vsHasBindless = YES;
                    const uint32_t lastSlot = (b.kind == A830_AIR_BIND_TEX_MIP_TABLE)
                        ? (b.desc_slot + b.buffer_size - 1u)
                        : b.desc_slot;
                    if (lastSlot > pso->_vsMaxDescSlot) pso->_vsMaxDescSlot = lastSlot;
                }
            }
            if (vr.inline_samplers && vr.inline_sampler_count > 0u) {
                pso->_vsInlineSamplers.assign(vr.inline_samplers, vr.inline_samplers + vr.inline_sampler_count);
                for (const auto &is : pso->_vsInlineSamplers) {
                    if (is.desc_set != 0u) continue;
                    pso->_vsHasBindless = YES;
                    if (is.desc_slot > pso->_vsMaxDescSlot) pso->_vsMaxDescSlot = is.desc_slot;
                    A830PrebakedInlineSampler ps{};
                    ps.descSlot = is.desc_slot;
                    if (!a830BakeInlineSamplerDesc(is, ps.hwDesc)) {
                        a830_air_shader_free(&vsShader);
                        a830_air_shader_free(&fsShader);
                        if (error) {
                            *error = [NSError errorWithDomain:@"A830DirectMetal" code:3
                                                     userInfo:@{NSLocalizedDescriptionKey: @"Failed to pack inline sampler descriptor"}];
                        }
                        return nil;
                    }
                    pso->_vsPrebakedSamplers.push_back(ps);
                }
            }
            // Capture MTLVertexDescriptor -> compact VFD bindings + attributes matching ir3 VS inputs
            if (desc.vertexDescriptor && vr.inputs && vr.input_count > 0u) {
                MTLVertexDescriptor *vd = desc.vertexDescriptor;
                int32_t metalToBinding[32];
                for (int i = 0; i < 32; ++i) metalToBinding[i] = -1;
                for (uint32_t ii = 0u; ii < vr.input_count; ++ii) {
                    const auto &inSlot = vr.inputs[ii];
                    if (inSlot.sysval || inSlot.regid == A830_AIR_INVALID_REGID || inSlot.location >= 31u) continue;
                    MTLVertexAttributeDescriptor *ad = vd.attributes[inSlot.location];
                    if (!ad || ad.format == MTLVertexFormatInvalid || ad.bufferIndex >= 31u) continue;
                    const uint32_t nmFmt = a830::pm4::mtlVertexFormatToNm(static_cast<uint32_t>(ad.format));
                    if (nmFmt == A830_VTX_FMT_NONE) continue;
                    const uint32_t mb = static_cast<uint32_t>(ad.bufferIndex);
                    if (metalToBinding[mb] < 0) {
                        if (pso->_vfdBindings.size() >= 16u) continue;
                        MTLVertexBufferLayoutDescriptor *ld = vd.layouts[mb];
                        A830VfdBindingSpec bs{};
                        bs.metalBufferIndex = mb;
                        const BOOL isConstStep = (ld != nil) &&
                            (ld.stepFunction == MTLVertexStepFunctionConstant ||
                             (ld.stepFunction == MTLVertexStepFunctionPerInstance && ld.stepRate == 0));
                        bs.stride = (!ld || isConstStep) ? 0u : static_cast<uint32_t>(ld.stride);
                        if (ld && !isConstStep && ld.stepFunction == MTLVertexStepFunctionPerInstance) {
                            const uint32_t sr = static_cast<uint32_t>(std::min<NSUInteger>(ld.stepRate, 0xFFFFu));
                            bs.stepFunction = 1u | (sr << 16u);
                        } else {
                            bs.stepFunction = 0u;
                        }
                        metalToBinding[mb]  = static_cast<int32_t>(pso->_vfdBindings.size());
                        pso->_vfdBindings.push_back(bs);
                    }
                    if (pso->_vfdAttrs.size() < 16u) {
                        const uint32_t ai = static_cast<uint32_t>(pso->_vfdAttrs.size());
                        if (ii < 32u) {
                            vfdAttrInputIdx[ai] = ii;
                        } else {
                            vfdAttrBsOk = false;
                        }
                        A830VfdAttrSpec as{};
                        as.bindingSlot = static_cast<uint32_t>(metalToBinding[mb]);
                        as.offset      = static_cast<uint32_t>(ad.offset);
                        as.nmFormat    = nmFmt;
                        as.dstRegid    = (static_cast<uint32_t>(inSlot.regid) & 0xFFu) |
                                         ((static_cast<uint32_t>(inSlot.compmask) & 0xFu) << 8u);
                        pso->_vfdAttrs.push_back(as);
                    }
                }
            }
        }
        if (hasFs && a830AllocBo(_boConn, _boCtxHandle, fsShader.ir3_byte_count, A830_BO_CPU_MAP, pso->_fsBo)) {
            std::memcpy(pso->_fsBo.cpuPtr, fsShader.ir3_bytes, fsShader.ir3_byte_count);
            pso->_fsIr3Bytes = static_cast<uint32_t>(fsShader.ir3_byte_count);
            const auto &fr = fsShader.reflection;
            pso->_fsConstsUboIdx    = fr.consts_ubo_idx;
            pso->_fsConstDataOffset = fr.constant_data_offset;
            pso->_fsConstDataSize   = fr.constant_data_size;
            pso->_fsImmOffsetVec4   = fr.imm_const_offset_vec4;
            if (fr.imm_words && fr.imm_word_count > 0u) {
                pso->_fsImmWords.assign(fr.imm_words, fr.imm_words + fr.imm_word_count);
            }
            if (fr.bindings && fr.binding_count > 0u) {
                pso->_fsBindings.assign(fr.bindings, fr.bindings + fr.binding_count);
                for (const auto &b : pso->_fsBindings) {
                    if (b.kind == A830_AIR_BIND_FRAMEBUFFER_FETCH || b.desc_set != 1u) continue;
                    pso->_fsHasBindless = YES;
                    const uint32_t lastSlot = (b.kind == A830_AIR_BIND_TEX_MIP_TABLE)
                        ? (b.desc_slot + b.buffer_size - 1u)
                        : b.desc_slot;
                    if (lastSlot > pso->_fsMaxDescSlot) pso->_fsMaxDescSlot = lastSlot;
                }
            }
            if (fr.inline_samplers && fr.inline_sampler_count > 0u) {
                pso->_fsInlineSamplers.assign(fr.inline_samplers, fr.inline_samplers + fr.inline_sampler_count);
                for (const auto &is : pso->_fsInlineSamplers) {
                    if (is.desc_set != 1u) continue;
                    pso->_fsHasBindless = YES;
                    if (is.desc_slot > pso->_fsMaxDescSlot) pso->_fsMaxDescSlot = is.desc_slot;
                    A830PrebakedInlineSampler ps{};
                    ps.descSlot = is.desc_slot;
                    if (!a830BakeInlineSamplerDesc(is, ps.hwDesc)) {
                        a830_air_shader_free(&vsShader);
                        a830_air_shader_free(&fsShader);
                        if (error) {
                            *error = [NSError errorWithDomain:@"A830DirectMetal" code:3
                                                     userInfo:@{NSLocalizedDescriptionKey: @"Failed to pack inline sampler descriptor"}];
                        }
                        return nil;
                    }
                    pso->_fsPrebakedSamplers.push_back(ps);
                }
            }
        }

        if (hasVs && pso->_vsBo.iova != 0ULL) {
            A830RenderPipelineMrtState mrts[8]{};
            uint32_t mrtCount = 0u;
            for (NSUInteger i = 0; i < 8; ++i) {
                MTLRenderPipelineColorAttachmentDescriptor *ca = desc.colorAttachments[i];
                if (!ca || ca.pixelFormat == MTLPixelFormatInvalid) continue;
                mrts[i].pixel_format     = a830::pm4::mtlPixelFormatToNm(static_cast<uint32_t>(ca.pixelFormat));
                mrts[i].color_write_mask = a830::pm4::mtlColorWriteMaskToNm(static_cast<uint32_t>(ca.writeMask));
                mrts[i].blend_enable     = ca.blendingEnabled ? 1u : 0u;
                mrts[i].src_rgb_factor   = static_cast<uint8_t>(a830::pm4::mtlBlendFactorToNm(static_cast<uint32_t>(ca.sourceRGBBlendFactor)));
                mrts[i].dst_rgb_factor   = static_cast<uint8_t>(a830::pm4::mtlBlendFactorToNm(static_cast<uint32_t>(ca.destinationRGBBlendFactor)));
                mrts[i].rgb_blend_op     = static_cast<uint8_t>(a830::pm4::mtlBlendOpToNm(static_cast<uint32_t>(ca.rgbBlendOperation)));
                mrts[i].src_alpha_factor = static_cast<uint8_t>(a830::pm4::mtlBlendFactorToNm(static_cast<uint32_t>(ca.sourceAlphaBlendFactor)));
                mrts[i].dst_alpha_factor = static_cast<uint8_t>(a830::pm4::mtlBlendFactorToNm(static_cast<uint32_t>(ca.destinationAlphaBlendFactor)));
                mrts[i].alpha_blend_op   = static_cast<uint8_t>(a830::pm4::mtlBlendOpToNm(static_cast<uint32_t>(ca.alphaBlendOperation)));
                mrtCount = static_cast<uint32_t>(i + 1u);
            }
            if (mrtCount == 0u) {
                mrts[0].pixel_format = A830_CB_FMT_BGRA8_UNORM;
                mrts[0].color_write_mask = 0xFu;
                mrtCount = 1u;
            }
            pso->_pipeBundle = a830BuildRenderPipelineBundle(
                pso->_vsBo.iova, vsShader.reflection,
                hasFs ? pso->_fsBo.iova : 0ULL, hasFs ? &fsShader.reflection : nullptr,
                hasVs ? &linkage : nullptr,
                static_cast<uint32_t>(desc.rasterSampleCount ? desc.rasterSampleCount : 1),
                mrtCount, mrts);
            if (desc.alphaToCoverageEnabled) {
                pso->_pipeBundle.ext2.ext2_flags |= A830_EXT2_FLAG_ALPHA_TO_COVERAGE;
            }
            if (desc.alphaToOneEnabled) {
                pso->_pipeBundle.ext2.ext2_flags |= A830_EXT2_FLAG_ALPHA_TO_ONE;
            }
            if (!desc.rasterizationEnabled) {
                pso->_pipeBundle.ext2.ext2_flags |= A830_EXT2_FLAG_RASTER_DISCARD;
            }
            // Allocate 6-SP private scratch memory BOs if VS or FS spills registers (pvtmem_size_bytes > 0).
            // SP_*_PVT_MEM_SIZE is PER-SP stride; Adreno 830 has 6 SPs (matches nmv2_pm4_encoder.c:5399).
            auto calcPvtLayout = [](uint32_t rawBytes, bool perWave, uint64_t &outP2, uint64_t &outPerSp) {
                const uint64_t pf = (static_cast<uint64_t>(rawBytes) + 511ULL) & ~511ULL;
                uint64_t p2 = 512ULL;
                while (p2 < pf && p2 < (1ULL << 20)) p2 <<= 1u;
                const uint64_t slots = perWave ? 8192ULL : 4096ULL;
                outP2    = p2;
                outPerSp = ((p2 * slots) + 4095ULL) & ~4095ULL;
            };
            auto allocStagePvt = [&](uint32_t rawBytes, bool perWave, A830BoAllocation &outBo,
                                     uint64_t &outVa, uint32_t &outPerItem, uint32_t &outPerSp) {
                uint64_t p2 = 0ULL, perSp = 0ULL;
                calcPvtLayout(rawBytes, perWave, p2, perSp);
                if (a830AllocBo(_boConn, _boCtxHandle, perSp * 6ULL, 0u, outBo)) {
                    outVa      = outBo.iova;
                    outPerItem = static_cast<uint32_t>(p2);
                    outPerSp   = static_cast<uint32_t>(perSp);
                }
            };
            const bool bsNeedsPvt = (wantBs && bsIova != 0ULL && vsShader.reflection.bs_pvtmem_size_bytes > 0u);
            const bool bsPw = (vsShader.reflection.bs_flags & (1u << 2)) != 0u;
            if (vsShader.reflection.pvtmem_size_bytes > 0u || bsNeedsPvt) {
                const bool vsPw = (vsShader.reflection.flags & A830_AIR_REFL_PVTMEM_PER_WAVE) != 0u;
                uint64_t vsP2 = 0ULL, vsPerSp = 0ULL, bsP2 = 0ULL, bsPerSp = 0ULL;
                if (vsShader.reflection.pvtmem_size_bytes > 0u) {
                    calcPvtLayout(vsShader.reflection.pvtmem_size_bytes, vsPw, vsP2, vsPerSp);
                }
                if (bsNeedsPvt) {
                    calcPvtLayout(vsShader.reflection.bs_pvtmem_size_bytes, bsPw, bsP2, bsPerSp);
                }
                const uint64_t sharedPerSp = (vsPerSp > bsPerSp) ? vsPerSp : bsPerSp;
                if (a830AllocBo(_boConn, _boCtxHandle, sharedPerSp * 6ULL, 0u, pso->_vsPvtBo)) {
                    if (vsShader.reflection.pvtmem_size_bytes > 0u) {
                        pso->_pipeBundle.ext2.vs_pvtmem_va            = pso->_vsPvtBo.iova;
                        pso->_pipeBundle.ext2.vs_pvtmem_size_per_item = static_cast<uint32_t>(vsP2);
                        pso->_pipeBundle.ext2.vs_pvtmem_total_size    = static_cast<uint32_t>(vsPerSp);
                        if (vsPw) pso->_pipeBundle.ext2.ext2_flags |= A830_EXT2_FLAG_VS_PVT_PER_WAVE;
                    }
                    if (bsNeedsPvt) {
                        bsPvtVa      = pso->_vsPvtBo.iova;
                        bsPvtPerItem = static_cast<uint32_t>(bsP2);
                        bsPvtTotal   = static_cast<uint32_t>(bsPerSp);
                    }
                } else if (bsNeedsPvt) {
                    wantBs = false;
                }
            }
            if (hasFs && fsShader.reflection.pvtmem_size_bytes > 0u) {
                const bool pw = (fsShader.reflection.flags & A830_AIR_REFL_PVTMEM_PER_WAVE) != 0u;
                allocStagePvt(fsShader.reflection.pvtmem_size_bytes, pw, pso->_fsPvtBo,
                              pso->_pipeBundle.ext2.fs_pvtmem_va,
                              pso->_pipeBundle.ext2.fs_pvtmem_size_per_item,
                              pso->_pipeBundle.ext2.fs_pvtmem_total_size);
                if (pw && pso->_pipeBundle.ext2.fs_pvtmem_va) {
                    pso->_pipeBundle.ext2.ext2_flags |= A830_EXT2_FLAG_FS_PVT_PER_WAVE;
                }
            }
            a830_pso_fill_draw_template(&pso->_pipeBundle.pl,
                                        &pso->_pipeBundle.mrt,
                                        &pso->_pipeBundle.link,
                                        &pso->_pipeBundle.ext2,
                                        &pso->_vsIr3,
                                        &pso->_fsIr3,
                                        &pso->_psoDrawTemplate);
            if (hasFs && fsShader.reflection.num_sampler_prefetch > 0u) {
                static_assert(A830_AIR_MAX_SAMPLER_PREFETCH == A830_MAX_SAMPLER_PREFETCH,
                              "AIR and PM4 sampler prefetch capacities must match");
                const auto &fr = fsShader.reflection;
                A830EmitStatus pfSt = A830_EMIT_ERR_INVALID_ARGUMENT;
                if (fr.num_sampler_prefetch <= A830_MAX_SAMPLER_PREFETCH) {
                    fsPrefetch.count = fr.num_sampler_prefetch;
                    fsPrefetch.end_of_quad = fr.prefetch_end_of_quad ? 1u : 0u;
                    for (uint32_t i = 0u; i < fr.num_sampler_prefetch; ++i) {
                        const A830AirSamplerPrefetch &src = fr.sampler_prefetch[i];
                        A830FsPrefetchCmd &dst = fsPrefetch.cmds[i];
                        dst.samp_bindless_id = src.samp_bindless_id;
                        dst.tex_bindless_id  = src.tex_bindless_id;
                        dst.src              = src.src;
                        dst.samp_id          = src.samp_id;
                        dst.tex_id           = src.tex_id;
                        dst.dst              = src.dst;
                        dst.wrmask           = src.wrmask;
                        dst.half_precision   = src.half_precision;
                        dst.bindless         = src.bindless;
                        dst.cmd              = src.tex_opc;
                    }
                    pfSt = a830_pso_apply_fs_prefetch(&pso->_fsIr3, &pso->_psoDrawTemplate, &fsPrefetch);
                }
                if (pfSt != A830_EMIT_OK) {
                    a830NoteErrorOnce("fs-prefetch", static_cast<NSInteger>(pfSt),
                                      "FS sampler prefetch FAIL fs=%s st=%d count=%u",
                                      fsFn.name ? [fsFn.name UTF8String] : "(null)",
                                      static_cast<int>(pfSt), fr.num_sampler_prefetch);
                    a830_air_shader_free(&vsShader);
                    a830_air_shader_free(&fsShader);
                    if (error) {
                        *error = [NSError errorWithDomain:@"A830DirectMetal"
                                                     code:static_cast<NSInteger>(pfSt)
                                                 userInfo:@{NSLocalizedDescriptionKey: @"a830_pso_apply_fs_prefetch failed"}];
                    }
                    return nil;
                }
                fsPrefetchPtr = &fsPrefetch;
            }
            // Pre-bake all immutable PSO draw-template fields once at creation time (zero per-draw work).
            if (pso->_vsImmWords.size() >= 4u) {
                const uint32_t cnt = static_cast<uint32_t>(pso->_vsImmWords.size() / 4u);
                pso->_vsImmSpan.dst_vec4   = pso->_vsImmOffsetVec4;
                pso->_vsImmSpan.count_vec4 = cnt;
                pso->_vsImmSpan.dwords     = pso->_vsImmWords.data();
                pso->_psoDrawTemplate.vs_const_spans      = &pso->_vsImmSpan;
                pso->_psoDrawTemplate.vs_const_span_count = 1u;
                pso->_psoDrawTemplate.vs_const_max_vec4   = pso->_vsImmOffsetVec4 + cnt;
            }
            if (pso->_fsImmWords.size() >= 4u) {
                const uint32_t cnt = static_cast<uint32_t>(pso->_fsImmWords.size() / 4u);
                pso->_fsImmSpan.dst_vec4   = pso->_fsImmOffsetVec4;
                pso->_fsImmSpan.count_vec4 = cnt;
                pso->_fsImmSpan.dwords     = pso->_fsImmWords.data();
                pso->_psoDrawTemplate.fs_const_spans      = &pso->_fsImmSpan;
                pso->_psoDrawTemplate.fs_const_span_count = 1u;
                pso->_psoDrawTemplate.fs_const_max_vec4   = pso->_fsImmOffsetVec4 + cnt;
            }
            if (pso->_vsConstsUboIdx >= 0 && pso->_vsConstsUboIdx < 16 && pso->_vsConstDataSize > 0u) {
                const uint32_t u = static_cast<uint32_t>(pso->_vsConstsUboIdx);
                const uint64_t uva = pso->_vsBo.iova + pso->_vsConstDataOffset;
                const uint32_t vec4s = static_cast<uint32_t>(std::min<uint64_t>((pso->_vsConstDataSize + 15ULL) / 16ULL, 0x7FFFULL));
                pso->_psoDrawTemplate.vs_ubo_mask |= static_cast<uint16_t>(1u << u);
                pso->_psoDrawTemplate.vs_ubo_desc[u][0] = pm4_a830_pack_ubo_dw0(uva);
                pso->_psoDrawTemplate.vs_ubo_desc[u][1] = pm4_a830_pack_ubo_dw1(uva, vec4s);
            }
            if (pso->_fsConstsUboIdx >= 0 && pso->_fsConstsUboIdx < 16 && pso->_fsConstDataSize > 0u) {
                const uint32_t u = static_cast<uint32_t>(pso->_fsConstsUboIdx);
                const uint64_t uva = pso->_fsBo.iova + pso->_fsConstDataOffset;
                const uint32_t vec4s = static_cast<uint32_t>(std::min<uint64_t>((pso->_fsConstDataSize + 15ULL) / 16ULL, 0x7FFFULL));
                pso->_psoDrawTemplate.fs_ubo_mask |= static_cast<uint16_t>(1u << u);
                pso->_psoDrawTemplate.fs_ubo_desc[u][0] = pm4_a830_pack_ubo_dw0(uva);
                pso->_psoDrawTemplate.fs_ubo_desc[u][1] = pm4_a830_pack_ubo_dw1(uva, vec4s);
            }
            uint8_t fbNtex = 0u;
            if (pso->_fsIr3.uses_fb_fetch) {
                for (uint32_t rt = 0u; rt < 8u; ++rt) {
                    if ((pso->_fsIr3.fb_fetch_mask & (1u << rt)) != 0u) fbNtex = static_cast<uint8_t>(rt + 1u);
                }
            }
            pso->_fbNtex = fbNtex;
            pso->_psoDrawTemplate.fb_fetch_ntex         = fbNtex;
            pso->_psoDrawTemplate.fb_fetch_use_indirect = (fbNtex != 0u) ? 1u : 0u;
            pso->_singlePrimCat = (pso->_psoDrawTemplate.fs_uses_uav_store != 0u) ? 1u : ((fbNtex != 0u) ? 2u : 0u);
            uint32_t psoMrtMask = 0u;
            const uint32_t effMrtCnt = std::min<uint32_t>(pso->_pipeBundle.mrt.mrt_count, 8u);
            for (uint32_t mi = 0u; mi < effMrtCnt; ++mi) {
                if (pso->_pipeBundle.mrt.mrts[mi].pixel_format != A830_CB_FMT_NONE) {
                    psoMrtMask |= (1u << mi);
                }
            }
            pso->_psoMrtMask = psoMrtMask;
            pso->_hasRealShaders = YES;
            if (a830DebugQcEnabledForStat(_primaryQueue ? a830QueueStat(_primaryQueue) : nullptr)) {
                a830LogDiag("[A830Dbg] PSO vs=%s fs=%s vfdB=%zu vfdA=%zu vsBind=%zu vsInlSmp=%zu fsBind=%zu fsInlSmp=%zu mrt0Blend=%u(sRGB=%u,dRGB=%u)",
                        vsFn.name ? [vsFn.name UTF8String] : "?",
                        fsFn.name ? [fsFn.name UTF8String] : "?",
                        pso->_vfdBindings.size(), pso->_vfdAttrs.size(),
                        pso->_vsBindings.size(), pso->_vsInlineSamplers.size(),
                        pso->_fsBindings.size(), pso->_fsInlineSamplers.size(),
                        mrts[0].blend_enable, mrts[0].src_rgb_factor, mrts[0].dst_rgb_factor);
                for (const auto &b : pso->_vsBindings) {
                    a830LogDiag("  VS bind: kind=%u metalIdx=%u set=%u slot=%u sz=%llu",
                            b.kind, b.metal_index, b.desc_set, b.desc_slot, (unsigned long long)b.buffer_size);
                }
                for (const auto &b : pso->_fsBindings) {
                    a830LogDiag("  FS bind: kind=%u metalIdx=%u set=%u slot=%u sz=%llu",
                            b.kind, b.metal_index, b.desc_set, b.desc_slot, (unsigned long long)b.buffer_size);
                }
                for (const auto &is : pso->_fsInlineSamplers) {
                    a830LogDiag("  FS inlSmp: set=%u slot=%u min=%u mag=%u addr=%u,%u unnorm=%u",
                            is.desc_set, is.desc_slot, is.min_filter, is.mag_filter, is.address_s, is.address_t, is.unnormalized_coords);
                }
                for (const auto &a : pso->_vfdAttrs) {
                    a830LogDiag("  VFD attr: bslot=%u off=%u nmFmt=%u reg=%u",
                            a.bindingSlot, a.offset, a.nmFormat, a.dstRegid);
                }
            }
        }

        if (a830AllocBo(_boConn, _boCtxHandle, 4096ULL, A830_BO_CPU_MAP | A830_BO_IB1, pso->_pm4Bo)) {
            uint32_t sdsWords = 0u;
            A830VfdDestPayload vsVfdDest{};
            if (pso->_hasRealShaders) {
                const uint32_t vfdCnt = static_cast<uint32_t>(pso->_vfdAttrs.size());
                vsVfdDest.count = vfdCnt;
                for (uint32_t i = 0u; i < vfdCnt; ++i) {
                    const auto &as = pso->_vfdAttrs[i];
                    bool isFloat = true;
                    uint32_t writemask = 0xFu;
                    uint32_t vswap = 0u;
                    (void)a830_map_vertex_format_vfd_ex(as.nmFormat, &isFloat, &writemask, &vswap);
                    const uint32_t dstReg   = as.dstRegid & 0xFFu;
                    const uint32_t shaderWm = (as.dstRegid >> 8u) & 0xFu;
                    const uint32_t effWm    = shaderWm ? shaderWm : writemask;
                    vsVfdDest.dest_cntl[i]  = (effWm & 0xFu) | ((dstReg & 0xFFu) << 4u);
                }
            }
            if (pso->_hasRealShaders &&
                a830_pm4_compile_pso_draw_state_ex(&pso->_pipeBundle.pl,
                                                   &pso->_pipeBundle.mrt,
                                                   &pso->_pipeBundle.link,
                                                   &pso->_pipeBundle.ext2,
                                                   fsPrefetchPtr,
                                                   &vsVfdDest,
                                                   reinterpret_cast<uint32_t *>(pso->_pm4Bo.cpuPtr),
                                                   1024u,
                                                   &sdsWords) == A830_EMIT_OK &&
                sdsWords > 0u) {
                pso->_sdsIova               = pso->_pm4Bo.iova;
                pso->_sdsDwords             = sdsWords;
                if (wantBs && bsIova != 0ULL && vfdAttrBsOk && pso->_vfdAttrs.size() <= 32u) {
                    const uint32_t alignedG0Words = (sdsWords + 3u) & ~3u;
                    if (alignedG0Words < 1024u) {
                        const auto &vr = vsShader.reflection;
                        A830BinningVsPayload bsPl{};
                        bsPl.bs_va                 = bsIova;
                        bsPl.bs_instrlen           = vr.bs_instrlen_blocks ? vr.bs_instrlen_blocks : 1u;
                        bsPl.bs_constlen_vec4s     = vr.bs_constlen_vec4s;
                        bsPl.bs_full_regs          = vr.bs_full_reg_footprint;
                        bsPl.bs_half_regs          = vr.bs_half_reg_footprint;
                        bsPl.bs_branchstack        = vr.bs_branchstack;
                        bsPl.bs_flags              = vr.bs_flags;
                        bsPl.bs_pvtmem_size_per_item = bsPvtPerItem;
                        bsPl.bs_pvtmem_total_size  = bsPvtTotal;
                        bsPl.bs_pvtmem_va          = bsPvtVa;
                        bsPl.bs_vtx_regid          = vr.bs_vtx_regid;
                        bsPl.bs_inst_regid         = vr.bs_inst_regid;
                        bsPl.bs_vs_out_count       = vr.bs_vs_out_count;
                        bsPl.bs_sp_out_reg_count   = vr.bs_sp_out_reg_count;
                        bsPl.bs_sp_vpc_dst_count   = vr.bs_sp_vpc_dst_count;
                        static_assert(sizeof(bsPl.bs_vs_out_reg) == sizeof(vr.bs_vs_out_reg),
                                      "bs_vs_out_reg size mismatch");
                        static_assert(sizeof(bsPl.bs_vs_vpc_dst) == sizeof(vr.bs_vs_vpc_dst),
                                      "bs_vs_vpc_dst size mismatch");
                        std::memcpy(bsPl.bs_vs_out_reg, vr.bs_vs_out_reg, sizeof(bsPl.bs_vs_out_reg));
                        std::memcpy(bsPl.bs_vs_vpc_dst, vr.bs_vs_vpc_dst, sizeof(bsPl.bs_vs_vpc_dst));
                        bsPl.bs_vpc_stride         = vr.bs_vpc_stride;
                        bsPl.bs_pos_loc            = vr.bs_pos_loc;
                        bsPl.bs_psize_loc          = vr.bs_psize_loc;
                        bsPl.bs_clip_mask          = vr.bs_clip_mask;
                        bsPl.bs_clip_dist_03_loc   = vr.bs_clip_dist_03_loc;
                        bsPl.bs_clip_dist_47_loc   = vr.bs_clip_dist_47_loc;
                        bsPl.bs_layer_loc          = vr.bs_layer_loc;
                        bsPl.bs_viewport_loc       = vr.bs_viewport_loc;
                        const uint32_t vfdCnt      = static_cast<uint32_t>(pso->_vfdAttrs.size());
                        bsPl.bs_vfd_dest_count     = vfdCnt;
                        for (uint32_t ai = 0u; ai < vfdCnt; ++ai) {
                            const uint32_t ii  = vfdAttrInputIdx[ai];
                            const uint32_t reg = vr.bs_attr_regid[ii];
                            const uint32_t cm  = vr.bs_attr_compmask[ii];
                            bsPl.bs_vfd_dest_cntl[ai] =
                                (reg == A830_AIR_INVALID_REGID || cm == 0u)
                                    ? (A830_AIR_INVALID_REGID << 4u)
                                    : ((cm & 0xFu) | ((reg & 0xFFu) << 4u));
                        }
                        uint32_t bsSdsWords = 0u;
                        if (a830_pm4_compile_binning_vs_sds(
                                &bsPl,
                                reinterpret_cast<uint32_t *>(pso->_pm4Bo.cpuPtr) + alignedG0Words,
                                1024u - alignedG0Words,
                                &bsSdsWords) == A830_EMIT_OK &&
                            bsSdsWords > 0u &&
                            alignedG0Words + bsSdsWords <= 1024u) {
                            pso->_bsSdsIova  = pso->_pm4Bo.iova + static_cast<uint64_t>(alignedG0Words) * 4ULL;
                            pso->_bsSdsWords = bsSdsWords;
                            pso->_binnable   = true;
                        }
                    }
                }
                pso->_psoHeader.magic       = a830::pm4::kPrebakedPsoMagic;
                pso->_psoHeader.chipId      = a830::pm4::kChipIdA830v2;
                pso->_psoHeader.pm4Dwords   = sdsWords;
                pso->_psoHeader.flags       = a830::pm4::kPsoFlagTrianglePipeline;
                pso->_psoHeader.pm4BlockIova = pso->_pm4Bo.iova;
                pso->_psoHeader.dgenRastMode = a830::pm4::kDgenRastLines;
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
            } else {
                a830::pm4::Pm4Writer pw(reinterpret_cast<uint32_t *>(pso->_pm4Bo.cpuPtr), 1024u);
                pw.emitReg(a830::gen8::reg::kPcDgenRastCntl, a830::pm4::kDgenRastLines);
                pso->_psoHeader.magic        = a830::pm4::kPrebakedPsoMagic;
                pso->_psoHeader.chipId       = a830::pm4::kChipIdA830v2;
                pso->_psoHeader.pm4Dwords    = pw.dwordsWritten();
                pso->_psoHeader.flags        = a830::pm4::kPsoFlagTrianglePipeline;
                pso->_psoHeader.pm4BlockIova = pso->_pm4Bo.iova;
                pso->_psoHeader.dgenRastMode = a830::pm4::kDgenRastLines;
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
            }
        }
    }

    if (reflection) {
        NSArray *vb = hasVs ? a830BuildReflectionBindings(vsShader.reflection) : @[];
        NSArray *fb = hasFs ? a830BuildReflectionBindings(fsShader.reflection) : @[];
        *reflection = [[A830DirectMetalRenderReflection alloc] initWithVertexBindings:vb fragmentBindings:fb];
    }

    a830_air_shader_free(&vsShader);
    a830_air_shader_free(&fsShader);
    return reinterpret_cast<id<MTLRenderPipelineState>>(pso);
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc error:(NSError **)error {
    return [self newRenderPipelineStateWithDescriptor:desc options:MTLPipelineOptionNone reflection:nil error:error];
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc
                           completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler {
    MTLRenderPipelineDescriptor *descCopy = [desc copy];
    dispatch_async(a830AsyncPsoQueue(), ^{
        @autoreleasepool {
            NSError *err = nil;
            id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithDescriptor:descCopy error:&err];
            if (handler) handler(pso, err);
        }
    });
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc
                                     options:(MTLPipelineOption)options
                           completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler {
    MTLRenderPipelineDescriptor *descCopy = [desc copy];
    dispatch_async(a830AsyncPsoQueue(), ^{
        @autoreleasepool {
            NSError *err = nil;
            MTLAutoreleasedRenderPipelineReflection refl = nil;
            id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithDescriptor:descCopy options:options reflection:&refl error:&err];
            if (handler) handler(pso, refl, err);
        }
    });
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithMeshDescriptor:(id)desc
                                                               options:(MTLPipelineOption)options
                                                            reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection
                                                                 error:(NSError **)error {
    (void)desc; (void)options;
    if (reflection) *reflection = nil;
    if (error) {
        A830_NOTE_UNSUPPORTED("Mesh render pipelines");
        *error = [NSError errorWithDomain:@"A830DirectMetal" code:99
                                 userInfo:@{NSLocalizedDescriptionKey: @"Mesh pipelines are not implemented"}];
    }
    return nil;
}

- (void)newRenderPipelineStateWithMeshDescriptor:(id)desc
                                         options:(MTLPipelineOption)options
                               completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler {
    NSError *err = nil;
    (void)[self newRenderPipelineStateWithMeshDescriptor:desc options:options reflection:nil error:&err];
    if (handler) handler(nil, nil, err);
}

@end
