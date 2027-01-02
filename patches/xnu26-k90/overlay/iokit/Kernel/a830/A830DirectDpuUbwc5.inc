// SPDX-License-Identifier: MIT
// A830DirectDpuUbwc5.inc -- DPU 12.0 UBWC 5.0 dual-pipe flip, sidecar, restore & quiesce.

// =========================================================================
// Static DPU UBWC 5.0 Sidecar & Direct Flip Helper (`a830_ubwc5=1`)
// =========================================================================
struct K90DpuMmio {
    vm_offset_t mdssBase = 0;

    bool ensureMapped() {
        if (mdssBase != 0) return true;
        mdssBase = ml_io_map(a830::scanout::kMdssPhysBase, 0x94000u);
        return mdssBase != 0;
    }
    inline uint32_t read32(a830::hw::MmioRegion, uint32_t off) const {
        return *reinterpret_cast<volatile uint32_t *>(mdssBase + off);
    }
    inline void write32(a830::hw::MmioRegion, uint32_t off, uint32_t v) const {
        *reinterpret_cast<volatile uint32_t *>(mdssBase + off) = v;
    }
    inline void write64(a830::hw::MmioRegion, uint32_t off, uint64_t v) const {
        *reinterpret_cast<volatile uint64_t *>(mdssBase + off) = v;
    }
    inline void barrier() const { __asm__ volatile("dsb sy" ::: "memory"); }
    inline void delayUs(uint32_t us) const { delay(us); }
};

static K90DpuMmio                                 gDpuMmio;
static a830::scanout::ScanoutUbwc5SidecarTable    gUbwc5Sidecar;

// Presenter-thread-owned DPU 12.0 UBWC 5.0 pipe state (serialized by MiniIOMobileFramebuffer fLock).
// Avoids rewriting non-double-buffered SSPP_UBWC_STATIC_CTRL / SSPP_FETCH_CONFIG or all 70 pipe
// registers mid-scanout on every 120 Hz flip or UBWC5<->Linear transition.
struct DpuUbwc5PipeState {
    bool     staticProgrammed = false;
    bool     staticIs10Bit    = false;
    bool     pipeActive       = false;
    bool     bootMdssSaved    = false;
    uint32_t bootMdssStatic   = 0u;
    uint32_t bootMdssCtrl2    = 0u;
    uint32_t bootMdssPred     = 0u;
    uint32_t width            = 0u;
    uint32_t height           = 0u;
    uint32_t pixelStride      = 0u;
    uint32_t metaStride       = 0u;
    uint32_t srcFormat        = 0u;
    uint32_t op0              = 0u;
    uint32_t op1              = 0u;
    uint64_t totalFlips       = 0ULL;
    uint64_t fastFlips        = 0ULL;
    uint64_t leaveCount       = 0ULL;
};
static DpuUbwc5PipeState                          gDpuUbwc5PipeState;

static void a830_sidecar_set_active_ubwc5(uint32_t sid, bool active) {
    if (sid == 0u || !gUbwc5SidecarLock) return;
    const IOInterruptState st = IOSimpleLockLockDisableInterrupt(gUbwc5SidecarLock);
    (void)gUbwc5Sidecar.setSurfaceUbwc5Active(sid, active);
    IOSimpleLockUnlockEnableInterrupt(gUbwc5SidecarLock, st);
}

static void a830_sidecar_activate_panel_ubwc5(MiniIOSurface *surf) {
    if (!surf || surf->sid == 0u || !gUbwc5SidecarLock) return;
    if (surf->info.width != a830::scanout::kK90LogicalW ||
        surf->info.height != a830::scanout::kK90LogicalH ||
        surf->ubwc5PixelOffset == 0u) {
        return;
    }
    {
        const IOInterruptState st = IOSimpleLockLockDisableInterrupt(gUbwc5SidecarLock);
        const bool updated = gUbwc5Sidecar.setSurfaceUbwc5Active(surf->sid, true);
        IOSimpleLockUnlockEnableInterrupt(gUbwc5SidecarLock, st);
        if (updated) return;
    }
    uint64_t boBytes = surf->info.allocSize;
    if (surf->memory) {
        const uint64_t cap = surf->memory->getCapacity();
        if (cap > PAGE_SIZE && (cap - PAGE_SIZE) > boBytes) {
            boBytes = cap - PAGE_SIZE;
        }
    }
    A830BindUbwc5Req req{};
    req.iosurface_id = surf->sid;
    req.width        = surf->info.width;
    req.height       = surf->info.height;
    req.pixel_offset = surf->ubwc5PixelOffset;
    req.pixel_stride = surf->ubwc5PixelStride;
    req.meta_stride  = surf->ubwc5MetaStride;
    req.format       = surf->ubwc5Format;
    const auto prep = a830::scanout::ScanoutUbwc5SidecarTable::prepareBind(
        req, boBytes, a830::scanout::kDpuIovaBase,
        0x000237FFu, 0x80000000u, 0x80000000u, true);
    if (prep.ok()) {
        const IOInterruptState st = IOSimpleLockLockDisableInterrupt(gUbwc5SidecarLock);
        (void)gUbwc5Sidecar.commitPreparedBind(prep);
        IOSimpleLockUnlockEnableInterrupt(gUbwc5SidecarLock, st);
    }
}


extern "C" bool a830_dpu_can_flip_ubwc5(uint32_t iosurface_id,
                                        uint32_t width,
                                        uint32_t height) {
    if (iosurface_id == 0u) return false;
    a830::scanout::Ubwc5SidecarEntry copy{};
    const bool ok = gUbwc5Sidecar.lookupCopyLockFree(iosurface_id, &copy);
    return ok && copy.geom.width == width && copy.geom.height == height;
}

extern "C" bool a830_dpu_try_flip_ubwc5(uint32_t iosurface_id,
                                        uint32_t dpu_iova,
                                        uint32_t width,
                                        uint32_t height,
                                        uint32_t boot_src_format,
                                        uint32_t boot_op0,
                                        uint32_t boot_op1,
                                        uint32_t extra_flush) {
    if (iosurface_id == 0u) return false;
    a830::scanout::Ubwc5SidecarEntry copy{};
    const bool found = gUbwc5Sidecar.lookupCopyLockFree(iosurface_id, &copy);
    if (!found || copy.geom.width != width || copy.geom.height != height) {
        return false;
    }
    if (!gDpuMmio.ensureMapped()) {
        return false;
    }
    auto liveGeom = copy.geom;
    liveGeom.dpuIova = dpu_iova;
    const auto plan = a830::scanout::planDualPipeUbwc5Scanout(
        liveGeom,
        a830::scanout::kK90PanelW0,
        a830::scanout::kK90PanelW1,
        a830::scanout::kK90PanelH,
        boot_src_format,
        boot_op0,
        boot_op1);
    if (!plan.valid) {
        return false;
    }
    a830::hw::Sm8750DpuUbwc5Hw<K90DpuMmio> dpuHw(gDpuMmio);
    const bool is10Bit = plan.pipe[0].is10BitDx;
    const bool needStatic = !gDpuUbwc5PipeState.staticProgrammed ||
                            (gDpuUbwc5PipeState.staticIs10Bit != is10Bit);
    const bool fastAddrOnly = gDpuUbwc5PipeState.pipeActive && !needStatic &&
                              gDpuUbwc5PipeState.width       == width &&
                              gDpuUbwc5PipeState.height      == height &&
                              gDpuUbwc5PipeState.pixelStride == copy.geom.pixelStride &&
                              gDpuUbwc5PipeState.metaStride  == copy.geom.metaStride &&
                              gDpuUbwc5PipeState.srcFormat   == plan.pipe[0].regSrcFormat &&
                              gDpuUbwc5PipeState.op0         == plan.pipe[0].regOpMode &&
                              gDpuUbwc5PipeState.op1         == plan.pipe[1].regOpMode;
    const uint32_t mdssStBefore = needStatic ? gDpuMmio.read32(a830::hw::MmioRegion::Mdss, a830::scanout::kMdssUbwcStatic) : 0u;
    const uint32_t mdssC2Before = needStatic ? gDpuMmio.read32(a830::hw::MmioRegion::Mdss, a830::scanout::kMdssUbwcCtrl2) : 0u;
    const uint32_t mdssPrBefore = needStatic ? gDpuMmio.read32(a830::hw::MmioRegion::Mdss, a830::scanout::kMdssUbwcPredictionMode) : 0u;
    if (needStatic && !gDpuUbwc5PipeState.bootMdssSaved) {
        gDpuUbwc5PipeState.bootMdssStatic = mdssStBefore;
        gDpuUbwc5PipeState.bootMdssCtrl2  = mdssC2Before;
        gDpuUbwc5PipeState.bootMdssPred   = mdssPrBefore;
        gDpuUbwc5PipeState.bootMdssSaved  = true;
    }
    const bool ok = dpuHw.programDualPipeFlip(plan, extra_flush, fastAddrOnly, needStatic);
    if (ok && needStatic) {
        const uint32_t mdssStAfter = gDpuMmio.read32(a830::hw::MmioRegion::Mdss, a830::scanout::kMdssUbwcStatic);
        const uint32_t mdssC2After = gDpuMmio.read32(a830::hw::MmioRegion::Mdss, a830::scanout::kMdssUbwcCtrl2);
        const uint32_t mdssPrAfter = gDpuMmio.read32(a830::hw::MmioRegion::Mdss, a830::scanout::kMdssUbwcPredictionMode);
        IOLog("a830: mdss ubwc5 top: static=%#x->%#x ctrl2=%#x->%#x pred=%#x->%#x\n",
              mdssStBefore, mdssStAfter, mdssC2Before, mdssC2After, mdssPrBefore, mdssPrAfter);
    }
    if (ok) {
        gDpuUbwc5PipeState.staticProgrammed = true;
        gDpuUbwc5PipeState.staticIs10Bit    = is10Bit;
        gDpuUbwc5PipeState.pipeActive       = true;
        gDpuUbwc5PipeState.width            = width;
        gDpuUbwc5PipeState.height           = height;
        gDpuUbwc5PipeState.pixelStride      = copy.geom.pixelStride;
        gDpuUbwc5PipeState.metaStride       = copy.geom.metaStride;
        gDpuUbwc5PipeState.srcFormat        = plan.pipe[0].regSrcFormat;
        gDpuUbwc5PipeState.op0              = plan.pipe[0].regOpMode;
        gDpuUbwc5PipeState.op1              = plan.pipe[1].regOpMode;
        gDpuUbwc5PipeState.totalFlips++;
        if (fastAddrOnly) gDpuUbwc5PipeState.fastFlips++;
    }
    static uint32_t sFlipLogs = 0u;
    if (ok && sFlipLogs < 8u) {
        ++sFlipLogs;
        IOLog("a830: ubwc5 flip #%u sid=%u iova=%#x fast=%u static=%u splitX=%u "
              "vig0(src0=%#x src2=%#x xy=%#x sz=%#x fmt=%#x op=%#x ctrl=%#x fetch=%#x str=%u/%u) "
              "vig1(src0=%#x src2=%#x xy=%#x sz=%#x fmt=%#x op=%#x skip=%u)\n",
              sFlipLogs, iosurface_id, dpu_iova, fastAddrOnly ? 1u : 0u, needStatic ? 1u : 0u, plan.splitX,
              plan.pipe[0].regSrc0Addr, plan.pipe[0].regSrc2Addr,
              plan.pipe[0].regSrcXy, plan.pipe[0].regSrcSize,
              plan.pipe[0].regSrcFormat, plan.pipe[0].regOpMode,
              plan.pipe[0].regUbwcStaticCtrl, plan.pipe[0].regFetchConfig,
              plan.pipe[0].regYStride0, plan.pipe[0].regYStride1,
              plan.pipe[1].regSrc0Addr, plan.pipe[1].regSrc2Addr,
              plan.pipe[1].regSrcXy, plan.pipe[1].regSrcSize,
              plan.pipe[1].regSrcFormat, plan.pipe[1].regOpMode,
              plan.pipe[1].ubwcLeftSkipPx);
    }
    return ok;
}

extern "C" uint32_t a830_ubwc5_scanout_backing_bytes(uint32_t width, uint32_t height, uint32_t format) {
    if ((gBootCapMask & A830_CAP_UBWC5) == 0u || width < 64u || height < 64u) {
        return 0u;
    }
    a830::pm4::Ubwc5Format fmt;
    if (format == 0x42475241u /* 'BGRA' */) {
        fmt = a830::pm4::Ubwc5Format::Bgra8Unorm;
    } else if (format == 0x6C313072u /* 'l10r' */) {
        fmt = a830::pm4::Ubwc5Format::Rgba10A2;
    } else {
        return 0u;
    }
    const auto lay = a830::pm4::computeA830Ubwc5Layout(width, height, fmt);
    if (!lay.valid || lay.total_size == 0ULL || lay.total_size > (15ULL << 20)) {
        return 0u;
    }
    return static_cast<uint32_t>(lay.total_size);
}

extern "C" void a830_ubwc5_unbind_surface(uint32_t iosurface_id) {
    if (iosurface_id != 0u && gUbwc5SidecarLock) {
        const IOInterruptState st = IOSimpleLockLockDisableInterrupt(gUbwc5SidecarLock);
        const bool removed = gUbwc5Sidecar.unbindBySurface(iosurface_id);
        IOSimpleLockUnlockEnableInterrupt(gUbwc5SidecarLock, st);
        if (removed) {
            a830BumpLayoutEpoch();
        }
    }
}


extern "C" void a830_dpu_restore_linear_after_ubwc5(void) {
    gDpuUbwc5PipeState.pipeActive = false;
    gDpuUbwc5PipeState.leaveCount++;
    if (!gDpuMmio.ensureMapped()) {
        return;
    }
    a830::hw::Sm8750DpuUbwc5Hw<K90DpuMmio> dpuHw(gDpuMmio);
    dpuHw.restoreLinearAfterUbwc5();
}

extern "C" void a830_dpu_quiesce_ubwc5(void) {
    gDpuUbwc5PipeState.pipeActive       = false;
    gDpuUbwc5PipeState.staticProgrammed = false;
    gDpuUbwc5PipeState.staticIs10Bit    = false;
    if (!gDpuMmio.ensureMapped()) {
        return;
    }
    // Called ONLY from fbd_quiesce() after linear splash scanout has latched,
    // restoring static UBWC/fetch & MDSS top registers to bootloader defaults before exit.
    a830::hw::Sm8750DpuUbwc5Hw<K90DpuMmio> dpuHw(gDpuMmio);
    dpuHw.quiesceUbwc5(gDpuUbwc5PipeState.bootMdssSaved,
                       gDpuUbwc5PipeState.bootMdssStatic,
                       gDpuUbwc5PipeState.bootMdssCtrl2,
                       gDpuUbwc5PipeState.bootMdssPred);
}

extern "C" void a830_dpu_log_ubwc5_latch(uint32_t iosurface_id,
                                         bool taken,
                                         uint32_t frames_before,
                                         uint32_t frames_after,
                                         uint32_t dpu_fsr,
                                         uint64_t fault_iova) {
    if (!gDpuMmio.ensureMapped()) {
        return;
    }
    const uint32_t b0 = a830::scanout::kMdpOffset + a830::scanout::kVig0Base;
    const uint32_t b1 = a830::scanout::kMdpOffset + a830::scanout::kVig1Base;
    const uint32_t err0 = gDpuMmio.read32(a830::hw::MmioRegion::Mdss, b0 + a830::scanout::sspp::kUbwcErrorStatus);
    const uint32_t err1 = gDpuMmio.read32(a830::hw::MmioRegion::Mdss, b1 + a830::scanout::sspp::kUbwcErrorStatus);
    const uint32_t fmt0 = gDpuMmio.read32(a830::hw::MmioRegion::Mdss, b0 + a830::scanout::sspp::kSrcFormat);
    const uint32_t op0  = gDpuMmio.read32(a830::hw::MmioRegion::Mdss, b0 + a830::scanout::sspp::kOpMode);
    const uint32_t op1  = gDpuMmio.read32(a830::hw::MmioRegion::Mdss, b1 + a830::scanout::sspp::kOpMode);
    const uint32_t ctl0 = gDpuMmio.read32(a830::hw::MmioRegion::Mdss, b0 + a830::scanout::sspp::kUbwcStaticCtrl);
    const uint32_t fch0 = gDpuMmio.read32(a830::hw::MmioRegion::Mdss, b0 + a830::scanout::sspp::kFetchConfig);
    const uint32_t flsh = gDpuMmio.read32(a830::hw::MmioRegion::Mdss, a830::scanout::kMdpOffset + 0x15000u + a830::hw::dpu_reg::kCtlFlush);
    IOLog("a830: ubwc5 latch sid=%u taken=%u intf1=%u->%u(+%u) "
          "flips=%llu fast=%llu leaves=%llu "
          "vig0_ubwc_err=%#x vig1_ubwc_err=%#x dpu_fsr=%#x fault=%#llx "
          "rb(fmt=%#x op0=%#x op1=%#x ctrl=%#x fetch=%#x ctl_flush=%#x)\n",
          iosurface_id, taken ? 1u : 0u, frames_before, frames_after,
          frames_after - frames_before,
          static_cast<unsigned long long>(gDpuUbwc5PipeState.totalFlips),
          static_cast<unsigned long long>(gDpuUbwc5PipeState.fastFlips),
          static_cast<unsigned long long>(gDpuUbwc5PipeState.leaveCount),
          err0, err1, dpu_fsr, static_cast<unsigned long long>(fault_iova),
          fmt0, op0, op1, ctl0, fch0, flsh);
}
