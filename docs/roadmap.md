# A830Direct 实施路线图与性能账本

状态图例：`✅ 真机实测通过` · `✅ 宿主通过` · `🔧 开发中` · `⏳ 待开始 / 待真机`

---

## 里程碑总览

### M1：零 Syscall 跨界 ABI + Split-TTBR SMMU + 无锁 HFI 投递底座
> **目标**：彻底消灭 `gGPULock`、热路径堆分配、同步 TLB 风暴与 0.7 ms 提交黑盒。

| 模块 | 路径 | 状态 | 验证方式 |
| --- | --- | :---: | --- |
| 跨界 ABI & 无锁 SPSC 环 | `abi/a830_ring_abi.h` | ✅ 宿主通过 | C11 + C++20 ASan/UBSan (`test_abi_c11`, `test_m1_abi_and_smmu`) |
| Split-TTBR 寄存器与 LLCC `0xF4` | `kernel/smmu/a830_smmu_regs.hpp` | ✅ 宿主通过 | `test_smmu_regs_and_hfi128` |
| 39-bit 2 MiB 大页引擎 & 独立 VA | `kernel/smmu/a830_pagetable.hpp` | ✅ 宿主通过 | `test_pagetable_2m_and_split`, `test_process_va_allocator` |
| ASID 分配器 & 延迟 TLBI 攒批 | `kernel/smmu/a830_tlb_batch.hpp` | ✅ 宿主通过 | `test_asid_and_tlb_batch` |
| Per-Surface / Per-Ring 写围栏 | `kernel/dispatch/a830_surface_fence.hpp` | ✅ 宿主通过 | `test_surface_fence` |
| HWSCHED 4 KiB 硬件队列编码器 | `kernel/dispatch/a830_hwsched_queue.hpp` | ✅ 宿主通过 | `test_hwsched_queue` |
| 无锁合并投递 & 选择性重放 | `kernel/dispatch/a830_dispatcher.hpp` | ✅ 宿主通过 | `test_m1_dispatch` (6 项场景全通) |
| XNU SM8750 硬件桥接底座（Split-TTBR + LLCC SCID 9 + 8 步复位 + DPU 双管翻转） | `kernel/hw/a830_hw_bridge.hpp` | ✅ 真机实测通过 | `test_hw_bridge` + K90 真机 Stage 1~4 全栈闭环（Split-TTBR `TCR=0xB5193519` + DPU 12.0 UBWC 5.0 双管零错直出） |
| XNU 8 方法控制面服务 & `ml_io_map`/`IOUserClient` 薄胶水 | `kernel/xnu/a830_xnu_service.hpp`, `kernel/xnu/a830_xnu_io_adapter.hpp` | ✅ 真机实测通过 | `test_xnu_service` + K90 真机全部 8 方法闭环（含 `IMPORT_IOSURFACE` + `BIND_SCANOUT_UBWC5` 实机联调） |
| `sop - sub` 延迟探针 & 真机集成清单 | `bench/sop_latency_probe.{hpp,cpp}`, `bench/sop_latency_probe_ios.cpp`, `docs/k90-bringup-checklist.md` | ✅ 真机实测通过 | K90 真机 Adreno 830v2 (`0x44050001`, Stage 1~4 全开, 160 MHz): RB0 `CP_NOP` **`sop-sub` P50 16.29 µs / P99 36.29 µs** (`feed-sub` P50 **0.16 µs**); Split-TTBR `CP_MEM_WRITE` P50 **35.17 µs** / P99 **40.92 µs** / max **48.29 µs** (**100.00% 0-syscall**) |
| K90 XNU 6 阶段 `boot-arg` Debug 补丁包与幂等注入脚本 | `patches/xnu26-k90/`, `scripts/apply-k90-xnu-debug-patch.sh` | ✅ 真机实测通过 (Stage 1~5 全通) | Stage 1 (`a830_llcc=1`) + Stage 2 (`a830_direct=1`) + Stage 3 (`a830_split_ttbr=1` CB0 `TCR=0xB5193519`, `TTBR1!=0`, `FSR=0`) + Stage 4 (`a830_ubwc5=1` DPU 12.0 双管 `x=603` 零错锁存) + Stage 5 (`05-a830-annibale-fastpath.patch`, `a830_fastpath=1 fb_pri=92` 消除 `tl: L` 锁堵 34→0) 全部在 K90 原生零 hack 内核跑通；`00-fix-mc-ce-neon-clobbers.patch` 真机原生通过 ARMv8/v9 CE SHA-512 自检 |

### M2：专用 Gen8 PM4 发射器 + 原地无锁 Metal 前端 + 纯静态 `ir3` 编译层
> **目标**：彻底脱离 Gallium/Vulkan，单次 draw/dispatch CPU 录制 `< 1.5 µs`。

| 模块 | 路径 | 状态 | 验证方式 |
| --- | --- | :---: | --- |
| Gen8 专用 PM4 编码 / 12MiB GMEM 分块 / CCHE / UBWC 5.0 | `metal/pm4/pm4_a830.hpp` | ✅ 宿主通过 | `test_m2_pm4_and_epoch` (奇偶校验、CCHE 屏障、K90 1×2 分块、UBWC 5.0、PSO 勘误) |
| Epoch 批量延迟回收池（零热路径 ARC） | `metal/runtime/epoch_pool.hpp` | ✅ 宿主通过 | `test_epoch_reclaim_pool` (ASan/UBSan 回绕与批量回收) |
| Inline Render / Compute Encoder & Zero-Syscall Queue | `metal/runtime/inline_encoder.hpp` | ✅ 宿主通过 | `test_m2_inline_encoder` (K90 1×2 GMEM、CCHE 自动屏障、端到端 SPSC→HWSCHED 闭环) & `bench/draw_overhead_bench` |
| 纯静态 Mesa `ir3` 后端接口与裁剪规范（零 Gallium/Vulkan/LLVM） | `compiler/mesa-ir3/a830_ir3_backend.{h,hpp}` | ✅ 真机实测通过 | `test_m2_ir3_backend` + Debian 13 Linux 全本机交叉编译 `liba830_ir3_static.a` (16M) + K90 真机 `a830-ir3-smoke-arm64e` (12 ms) & `a830-compute-probe-arm64e` (**65,536/65,536 精确匹配**, 1.76 ms 编译, 102.5 µs 执行) |
| 沙箱安全 PSO 预烘焙缓存（零 `mmap` + `flock` + SHA-256） | `compiler/pso-baker/a830_pso_pack_cache.hpp` | ✅ 宿主通过 | `test_m2_pso_baker` (跨进程 `functions0.{data,list}`、截断崩溃恢复、篡改拦截、热启动 0 编译) |
| 零 `libLLVM` AIR→NIR 前端与原生 `A830DirectMetal.bundle` | `compiler/air2nir/a830_air_bitcode.hpp`, `compiler/air2nir/a830_air_to_nir.cpp`, `metal/bundle/A830DirectMetal.mm` | ✅ 真机实测通过 | `test_m2_air_bitcode_and_gen8` + K90 真机 iOS 26 `Metal.framework` 加载 `A830DirectMetal.bundle`：实时 MSL→AIR→NIR→静态 `ir3` 编译 (15.33 ms, wave=64)，**4096/4096 位精确匹配**，连续 **100 次 `MTLCommandBuffer` 平均 96.89 µs (min 82.12 µs)** |

### M3：UBWC 5.0 压缩显存直出 DPU 扫描
> **目标**：显存带宽减半，120 Hz 单层显示功耗由 ~0.155 W 降至 ~0.08 W 级。

| 模块 | 路径 | 状态 | 验证方式 |
| --- | --- | :---: | --- |
| SM8750 UBWC 5.0 几何校验、Sidecar 表与 K90 `x=603` 双管切缝规划 | `kernel/scanout/a830_scanout_ubwc5.hpp` | ✅ 真机实测通过 | `test_m3_scanout_ubwc5` + K90 真机 DPU 12.0 实测（`SSPP_UBWC_STATIC_CTRL +0x044 = 0xC0000000`, `SSPP_FETCH_CONFIG +0x048 = 0x000C0087`, `VIG0/VIG1` 共基址 `src0/src2`, `vig0_ubwc_err=0`, `vig1_ubwc_err=0`, `dpu_fsr=0`） |
| K90 `1206×2622` 单 DSI `x=603` 切缝测试图生成器与真机 GPU→DPU 端到端探针 | `bench/ubwc5_seam_probe.{hpp,cpp}`, `bench/ubwc5_dpu_probe_ios.cpp` | ✅ 真机实测通过 | K90 真机实测 `linear` / `clear` / `gpu-solid` / `gpu-seam` 四模式全通：Adreno 830v2 A2D 硬件压缩 `1206×2622` 切缝图写入全部 `49,856` 个 `16×4` UBWC 5.0 tile（`tile37` 跨 `x=603` 编码 `0x37`），DPU 12.0 双管直出锁存零错，退出后平滑回退 SpringBoard 线性直出（待补整机功耗仪 A/B 对照） |

### M4：整机合成接管与极限调优（2026-12-29 整合规划基线）
> **目标**：先换底盘打掉 120 Hz `P` 卡顿，再引入经 SM8750 真机验证的纯 C++20 `air-to-nir`（Gen8 版）+ `pm4-a830` 核心冲刺纯净 `A830DirectMetal.bundle`（0 Vulkan / 0 Turnip / 0 Rust / 0 `libLLVM`）接管 QuartzCore / RenderBox，达成 120 Hz 桌面 P99 `< 8.33 ms`（0% 跨拍）。

#### 外部对标与“取精华、保优势”架构边界（`Snapdragon8Elite-Hackintosh` `metal-v2/`）
- **保留并发挥 `A830Direct` 独家优势（不倒退）**：
  1. **内核投递底座**：坚持真机已闭环的 **0-syscall 无锁 SPSC + HWSCHED RB0/RB1 抢占 + Split-TTBR0/TTBR1 + LLCC SCID 9**（不采纳 `NativeAdrenoABI` ioctl 提交）；
  2. **显示直出压缩**：坚持真机已闭环的 **DPU 12.0 双管 `x=603` + Adreno 830v2 UBWC 5.0 硬件压缩直出**（`Snapdragon8Elite-Hackintosh` scanout 仍强制 `TILE6_LINEAR`）；
  3. **纯 C++20 / ObjC++ 零 Rust 用户态**：不引入 `rust/metal-plan` 与 `rust/native-metal-v2-ffi`（彻底省去跨语言序列化开销与 `rust-pac-rewrite.py` `arm64e` PAC 脆弱点）。
- **精准吸收其 SM8750 真机实证资产（省去 A740→A830 重复试错）**：
  1. **Mesa `ir3` Gen8 Errata & Darwin 门禁**：落地 `patches/mesa/0001-mesa-26.3.3-darwin-a830-gen8.patch` + CI 机械硬门禁（`CTR_COUNT=0`、全栈 0 `@try/@catch/@finally`）；
  2. **纯 C++20 `air-to-nir` + `air-to-nir-gen8` + Format-v3 持久化缓存**：取代 M2 最小 Compute 原型，直接覆盖 VS/FS/CS 与 stitching graph；
  3. **纯 C/C++ `pm4-a830` 核心**：提炼 `nmv2_a830_regs.h` / `nmv2_pm4_encoder.c` / `descriptors_a830.cpp` / `gmem_a830.cpp`（3D/GMEM/SYSMEM/MSAA/YCbCr `500..505` 零拷贝、`min_slice_sz` 3D-only、`tile_all=1`），直连 `A830Direct` 原地编码器 + SPSC 环 + UBWC 5.0；
  4. **QuartzCore 实机优化经验**：`O(1)` BO-ref 哈希、批量 PKT4/7、Segment 尾 CCU Clean、FS Prefetch Invalidate 与三缓冲 pacing 核查。

#### 分阶段推进清单（按拍板顺序执行）

| 阶段 | 核心交付 | 状态 | 验收门槛 |
| --- | --- | :---: | --- |
| **Phase 0a：本机 Linux XNU 本地编译链** | `/opt/unixnu-linux` + `/root/K90/build-linux-xnu/build-k90-xnu-linux.sh`（全量 3m23s，**单文件增量 5s**，`NO_WIFI=1`，64 个 `A830Direct*` 符号 + `mc_ce_arm64.o` NEON 核验通过） | ✅ 真机实测通过 | 2026-12-30 K90 RAM 首启一次性进 iOS 26 SpringBoard，`A830DirectService` Stage 1~4 + Split-TTBR `TCR=0xB5193519` 全通 |
| **Phase 0b：M2 本机 Linux 交叉编译 + 原生 Compute 真机闭环** | `scripts/build-m2-linux.sh` (`clang-24` + `ld64.lld-24` + `sign_macho_4k.py`, 增量 ~15s) 产出 `liba830_ir3_static.a` + `a830-ir3-smoke` + `a830-compute-probe` + `A830DirectMetal.bundle`（0 Gallium/Vulkan/LLVM/Rust，`CTR_COUNT=0`，0 `@try`） | ✅ 真机实测通过 | K90 真机实测全通：`a830-compute-probe` **65,536/65,536** (1.76 ms 编译, 102.5 µs 执行)；`A830DirectMetal.bundle` 原生 iOS 26 MSL→AIR→NIR→ir3 **4096/4096**，100 次 `MTLCommandBuffer` 平均 **96.89 µs (min 82.12 µs)** |
| **Phase 1：先换底盘 — `AnnibaleGPU` 无锁化 + UBWC 5.0 120 Hz A/B** | `05-a830-annibale-fastpath.patch`（`a830_fastpath=1 fb_pri=92`）：per-client `fClientLock` + per-slot `context_slot_mtx[16]` + 无锁 `MiniIOSurfaceDrawn`/`kMsmWaitFence`/`kMsmGemCpuPrep` + 单次 TLBI `adreno8_bo_unmap_release` + 非阻塞 HFI MSGQ + 预提交 touch-boost + 锁外 5s 统计 | ✅ 真机实测通过 | 同内核冷启 10 手势 120 Hz A/B：`tl: L` **34→0** (`-100%`)，`backboardd` submit 锁排队 P99 **807→0 µs**、submit 总耗时 P50 **1,029→19 µs**（54×）、64 次 flush 中位数 **1,045→79 µs**（13.2×），120 Hz P95 **32.64→24.08 ms (-26.2%)** / P99 **53.12→43.56 ms (-18.0%)** |
| **Phase 2：Mesa 26.3.3 Gen8 加固 + 接入 Gen8 `air-to-nir`** | `patches/mesa/0001-mesa-26.3.3-darwin-a830-gen8.patch` 落地；引入零 Rust/零 `libLLVM` 纯 C++20 `nm_air` + `air-to-nir-gen8`（含 Errata #0~#6、Cubemap 净化 & fp32 `ddx/ddy`）+ Format-v3 原子落盘缓存（Darwin `CC_SHA256`）+ Gen8 64B Bindless UBO/SSBO 接入 `A830DirectMetal.bundle`（12 MiB `arm64e PAC00`, `CTR_COUNT=0`, 0 `@try`） | ✅ 真机实测通过 | K90 真机 iOS 26 实测全通：CS 冷编 **4.79 ms** → Format-v3 热缓存 **0.12 ms** (**40×**)；VS+FS（含 `half4` + `dfdx/dfdy` + `texture2d` + VPC 链接）冷编 **4.03 ms** → 热缓存 **0.18 ms**；Bindless Compute **4,096/4,096 位精确匹配**，连续 100 次 `MTLCommandBuffer` 平均 **73.01 µs (min 61.79 µs, max 79.33 µs)** |
| **Phase 3：纯 C++20 `pm4-a830` 3D 管线 + `A830Direct` 零拷贝融合** | 剥离 Rust，将 `pm4-a830` 3D/GMEM/SYSMEM/Descriptors/YCbCr 接入 `A830DirectMetal.bundle` + SPSC 环 + A2D UBWC 5.0（含 Errata #6 16-dw SSBO 门禁） | ✅ 真机实测通过 | K90 真机 `a830-metal-bundle-probe-arm64e` 全通（365 ms）：Compute 4096/4096、3D SYSMEM (`111.9 µs`)、3D GMEM 2×2 IB2 (`188.7 µs`)、2-Pass RTT+`dfdx/dfdy`、YCbCr 420v (`500`) 零拷贝、3D RT `1206×2622` → A2D UBWC 5.0 硬件压缩 (`902.8 µs`) |
| **Phase 4：纯净 `A830DirectMetal.bundle` 跑通真实 Apple QuartzCore 120 Hz** | 补齐 QuartzCore/RenderBox Metal SPI、12 MiB GMEM 4-Tile (`1248×672`) + 单录 GMEM IB2 `UINT32_MAX` FB-Fetch 自重定位、`A830DirectService` `anyFeederInflight()` + DCVS（160→1100 MHz）、双半围栏 16 MiB Scratch/IB Arena 与主上下文单调 Fence | ✅ 真机实测通过 | K90 真机 iOS 26 `QuartzCore.framework` `CARenderer` (`1206×2622`, 180 帧) A/B 全胜旧 Gallium：`pixelMatch=9/9 (maxChanDiff=1)`，常态 `mean=3.05 ms` (`327.7 fps`, +UBWC5 **`2.83 ms / 353.2 fps`**) vs Gallium `3.18 ms`；高载 `mean=3.86 ms` (+UBWC5 **`2.98 ms / 335.9 fps, P99=3.57 ms`**) vs Gallium `6.85 ms` (`9/180` 掉拍)，`A830Direct` 全程 **`0/180` 跨拍**（**< 8.33 ms**） |
| **Phase 5：真实 `SpringBoard + backboardd` 零拷贝接管** | `06-a830-metal-plugin-switch.patch`（`kern.a830_metal=2` 动态金丝雀切换）+ `IMPORT_USERPTR` + `gpu_coherent=1` + 精确 `fdl_pitch` Mipmap 布局 + `A830DirectService` `fLeft` 异步释放 | ✅ 真机实测通过 | K90 真机实跑完整 iOS 26 `SpringBoard + backboardd`（0 SMMU fault / 0 崩溃），画面像素干净，建立 10-gesture 120 Hz 真机 A/B 基线 |
| **Phase 6：异步完成队列解耦 + 单 CB 单 IB1 合并 + BO 复用池 + `TILE6_3`/12MiB GMEM** | 拆分 `_fenceWaitQueue`/`_handlerQueue` 恢复 CPU/GPU 真重叠、跨 Pass 合并为 1.00 IB1/cb、设备级 21-bucket Best-Fit BO 池 + 私有 RT 去 `CPU_MAP`、离屏 `TILE6_3` 与 12 MiB GMEM | ✅ 真机实测通过 | K90 真机 10-gesture 120 Hz：`79.4 fps`（`AppLib 63.0 fps`, `Home 90.0 fps`），AppLib `b->s` 降 65%、单 CB 提交 `22.6→1.00/cb`、`dirSched 0–2 µs`，0 SMMU fault / `tl: L = 0` |
| **Phase 7：整块合入 NativeMetal v59 编译器 + SYSMEM Turbo + 全引擎 SM8750 UBWC 5.0 离屏 RT** | 纯 C++20 `ir3_v59_opt.inc`（loop SR/unroll/UBO 提升/RO SSBO 窄化/SFU 下沉）、SYSMEM→SYSMEM 零冗余 CCU/WFI 排空 + Dirty-RT 精确 `RB→TPL1` 追踪、全四硬件引擎（3D RB MRT / GMEM Resolve / TPL1 / A2D Clear+Blit）SM8750 UBWC 5.0 + 离屏 Private UBWC 5.0 RT + IOSurface BO LRU 缓存 + 47-Pass 离线合成门禁 + 23 项真机像素回归 | ✅ 真机实测通过 | **离线三门禁 100% 全绿**（19/19 Host ASan/UBSan、47-pass `ccuCntl=1 / WFI=17 / ucheInv=15`、0 禁用库/0 `@try`/`CTR_COUNT=0`）；**K90 单次首启实测全通**：`a830_pixreg` **23/23 PASS (304 ms, 0 SMMU fault)**；10-gesture 120 Hz 提至 **`85.4 fps`**（`p50 10.96→9.01 ms`、`>17.5ms` 掉帧腰斩 `13.9%→6.8%`、AppLib 稳态 G2/4/6 达 **`77.7/78.0/76.7 fps`** `s->r 8.85→7.14 ms`、Home 达 **`95.0 fps`** 且 `b->s 2.34 ms` 反超 Arm A），前后截屏 100% 像素干净 |
| **Phase 8：异步 SurfaceFence + 精确零停顿 DCVS + Gen8 HW LRZ + 全进程 `a830_metal=1`** | CL0 无锁 `pending_surf[4]` + `MiniIOSurfaceDrawn` 异步 `SurfaceFence`（`-commit` 零阻塞）；`annibale_gpu_speed_prepare()` + `AnnibaleGPUTryLock()` 精确零停顿 DCVS（18 ms 上限仅限真实升频）；32 虚拟 SPSC 槽复用 16 硬件槽 + 按进程智能 Arena 尺寸；Mesa 26.3.3 位精确 Gen8 `A8XX` 3-slice HW LRZ（`36,864 B`）+ 消除 `RB→TPL1` 冗余 `EV_CACHE_CLEAN`（47-pass `ucheClean 15→2`）；补全 12 个标准 `MTLBlitCommandEncoder` selector（消除 `MercuryPosterExtension` 崩溃循环） | ✅ 真机实测通过 | **离线三门禁 100% 全绿**（19/19 Host ASan/UBSan、47-pass `ucheClean=2 / ccuCntl=1 / WFI=17`、0 禁用库/0 `@try`/`CTR_COUNT=0`）；**K90 全系统 `kern.a830_metal=1` 真机实测全通**：`a830_pixreg` **25/25 PASS (314 ms, 含 #24 HW LRZ 与 #25 Blit)**；10-gesture 120 Hz 跃升至 **`94.7 fps`**（+9.3 fps vs P7，**`p95=16.91 ms` / `>17.5ms=4.6%` / `tl: L=0` / Display `ready->done max=4.75 ms` 四项全面反超原厂 `AnnibaleMetal`**；Home **`102.6 fps`**、AppLib **`82.7 fps`** G6 **`87.9 fps`**），0 SMMU fault，前后截屏 100% 干净（注：`cameracaptured` 含 AIR `imgBlk`，生产建议配合 `kern.a830_metal_procs="!cameracaptured"`） |
| **Phase 9：全系统 100+ fps 终极收敛（Scanout UBWC 5.0 + PSO 预烘焙状态缓存 + AIR `imgBlk`）** | `backboardd` 主显示 Swapchain 零拷贝 UBWC 5.0 直扫、PSO 145-dw `CP_SET_DRAW_STATE` 预烘焙、`nm_air` Apple `imgBlk` + `MTLPipelineReflection` 零排除接管 | ✅ 真机实测通过 | K90 零排除全系统 `kern.a830_metal=1` 实测：`98.7 fps`（活跃 `106.7 fps`、Home `113.0 fps`），`27/27` 真机回归，0 SMMU fault / 0 相机崩溃 |
| **Phase 10：`EpochReclaimPool` + BO 池零 Miss + 默认 UBWC 5.0 直扫 + `MetalPackStore`/`AirCompilerPool`** | 锁外批量回收、256 MiB / 384 槽 BO 池、PM4 热路径打平 (`-O3`)、默认开启 `DPU 12.0 UBWC 5.0` 直扫 (`fb_planes=1`) 与原样复用 `MetalPackStore` + `AirCompilerPool` | ✅ 真机实测通过 | K90 全系统 `107.5 fps`（全面反超原厂 `99.7 fps` **+7.8 fps**，AppLib `103.8 fps`、`b->s 1.64 ms`、`tl: L=0`、`tl: f=0`） |
| **Phase 11：Sole `A830Direct` 零旧驱动回退 + 全路径 `SDS` / `SUBPASS_SLICE_FENCE` / 12 MiB 单块 GMEM + VS-Only VPC 根治** | 彻底移除 `AnnibaleGPU`/`AnnibaleMetal` 运行时回退（`metal=1 metal_native=1` 唯一驱动 + `bindfs` 内核挂载 + `vslots=64`）；多 Surface 16 槽并发围栏 + `DEFER_ACTIVE` 零闪烁 UBWC 5.0；保留全路径 PSO `SDS` + Mesa 26.3.3 A8XX `SUBPASS_SLICE_FENCE (0x36)` 零 WFI 同步 + 1×1 优先 12 MiB GMEM 分块；根治 `fragmentFunction == nil` VS-Only `VPC_VS_CNTL.POSITIONLOC=0xFF` 死锁 | ✅ 真机实测通过 | **K90 纯 Sole-A830 冷启零故障**（`/lib/AnnibaleMetal.bundle` 为空，0 HFI fatal / 0 SMMU fault / 0 UBWC err / 0 闪烁）；10 手势 120 Hz 再创新高 **`109.9 fps`**（**+10.2 fps** vs 原厂、AppLib **`112.0 fps`** 峰值 `117.7 fps`、Home2 **`113.3 fps`**、**P99 `18.33 ms` (-45.5%)**、`>17.5ms 1.8%`），23/23 Host ASan/UBSan 全绿 |
| **Phase 12：DPU 12.0 UBWC 5.0 真机扫出根治 + Tier-1 全系统着色器闭环 + `v0.3.15` 基座对齐 + 源头精简与空载休眠竞态根治** | 修复 SM8750 MDSS `CTRL_2=0x3→0x4` + `SSPP_UNPACK=0x03010002` + `sid=2` padding 与 5-write 快切；补齐 `MTLFunctionStitchingGraphSPI` / `EarlyReturnNode` / `simdgroup_matrix_8x8` / 浮点原子 CAS / 动态纹理选择 / `imageblock_slice` 等 v59 AIR 特性并修复 4 项运行时 bug；全栈基座对齐上游 `v0.3.15`；源头关闭 GMU `0x049b` trace timer；清理 Gen7/`ir3_safe`/`nm_pm4_a740_*`/`_callerBytes` CPU 双拷贝镜像与热路径 `fprintf`；单线程收口 `a830_feeder_thread` 空载休眠/唤醒根治 Run 1 500ms 卡死 | ✅ 真机实测通过 | **K90 `v0.3.15` 全栈实测创历史新高**：10 手势 120 Hz 达 **`112.9 fps`**（**+13.2 fps** vs 原厂、**+3.0 fps** vs Phase 11，840 步全部 `<50 ms`，AppLibrary **`108.9 fps`**、Home2 **`116.4 fps`** 峰值 `117.8`、`p50=8.29 / p95=15.95 / p99=18.07 / max=33.34 ms`、`>9.5ms=12.9%` / `>17.5ms=1.4%`、`ready->done` P99 **`4.43 ms`**）；3 轮深度空载降频（`160 MHz` + bus rest + RSCC 休眠）→ 瞬间唤醒压测 6/6 全通（`GPU is not done = 0`、新增 `freeze = 0`）；`unhandled HFI 0x049b = 0`、全部 `FAIL-FAST = 0`、编译 WARN = 0（Tier-1 清零，仅剩 `huemap` 64Mi 防 OOM 保护）；23/23 宿主 ASan/UBSan + 7 补丁零 fuzz 全绿 |

#### Mesa 26.3.3 vs `Snapdragon8Elite-Hackintosh` 6 条 Gen8 Errata + Darwin 源码审计台账（2026-12-29 实查）

| 编号 | 核查项 | `mesa-26.3.3` 上游现状（文件:行号） | 处置 |
| --- | --- | --- | --- |
| **D1 (致命)** | Darwin EL0 `mrs ctr_el0` 触发 `SIGILL`（`CTR_COUNT=0`） | `src/util/cache_ops_aarch64.c:33` 仍无条件内联 `mrs ctr_el0` | **已写入补丁** (`#if defined(__APPLE__)` 返回 64B line `0x04040000`) + CI `otool -tV` 门禁 |
| **D2** | iOS 沙箱 `_SC_PHYS_PAGES` 失败回退 `HW_MEMSIZE` | `src/util/os_misc.c:374` 直接 `return false` | **已写入补丁**（Apple 平台回退 `sysctl(CTL_HW, HW_MEMSIZE)`） |
| **D3** | 循环内 `fmad` 标量 ALU 误用 + `static int gcm` 数据竞争 | `ir3_compiler_nir.c:583` 未屏蔽 `loop_depth>0 && fmad`；`ir3_nir.c:331` 非原子读写 | **已写入补丁**（默认屏蔽循环 `fmad` 走 SALU + `__atomic_*` 读写 `gcm`） |
| **Errata #0** | 单 wavesize (`supports_double_threadsize=false`, 32 KiB SLM) | `freedreno_devices.py:1440` & `ir3.c:616` 已就位；但 `ir3.c:196` `ir3_should_double_threadsize()` **未检查该 flag** | **已写入补丁**（函数入口直接拦 `!supports_double_threadsize`） |
| **Errata #1** | `a0.x/a1.x` 写前后 & `dp2acc/dp4acc` 后 `>= 6` delay slots | `ir3_delay.c:72-77` 与 `ir3_legalize.c:537,609-618` **均未覆盖**消费端写 `a0/a1` 及 `dp2acc/dp4acc`（A830 仍继承 `has_dp4acc=True`） | **已写入补丁**（`gen >= 8` 全部强制 `>= 6` slots） |
| **Errata #2** | Gen8 `delay_slots = {alu=3, non_alu=6, cat3_src2_read=2}` | `ir3_compiler.c:251-253` 默认值即 `{3, 6, 2}` 且 `L320` 仅对 `gen==7` 覆写 | **上游已满足**（补丁显式固化 `else if (compiler->gen >= 8)`） |
| **Errata #3** | 禁止 Gen8 `cat4 (rptN)` + Gen8 EFU | `ir3.c:2101-2102` `ir3_supports_rpt()` `case 4` 仍放行除 `OPC_RCP` 外的所有 cat4 `(rptN)` | **已写入补丁**（`compiler->gen >= 8` `case 4` 恒返回 `false`） |
| **Errata #4** | 非 bindless `ldc` 常量长度 `<= 511` vec4（非 512） | `ir3_compiler.c:273-284` 对 `gen >= 7` 仍设为 `512` | **已写入补丁**（`gen >= 8` 全阶段压至 `511`） |
| **Errata #5** | Cubemap 全 0/NaN 坐标净化 + 禁止 fp16 `ddx/ddy`（扩 fp32） | `ir3_nir.c:1117` / `ir3_compiler.c:191` 未自动净化坐标或扩宽 fp16 导数 | **归口 Phase 2**：在 `air-to-nir` 前端 NIR lowering pass 强制处理 |
| **Errata #6** | A8xx 16-dw SSBO 描述符 `<= 2 GiB` 且 `dw4..15 = 0` | `freedreno_devices.py:1444` 已设 `2 GiB-1`；需 PM4 侧强制清零 `dw4..15` | **归口 Phase 3**：在 `pm4-a830` 描述符编码器加静态/运行门禁 |
| **额外观察** | `has_salu_int_narrowing_quirk` & `has_fs_tex_prefetch` | Mesa 26.3.3 `freedreno_devices.py:1499` 新增 `has_salu_int_narrowing_quirk=True`；`L1531` 提示 `a830` 可能需要关闭 `has_fs_tex_prefetch` | 记入 Phase 3 FS 实机首测观察项（对应 `patch-fs-prefetch-invalidate.py`） |

---

## 真机性能对照账本（REDMI K90 · SM8750 · Adreno 830v2 `0x44050001` 实测）

| 指标 | K90 旧 Gallium/IOKit 栈基线 | `A830Direct` 目标 | `A830Direct` 真机实测 |
| --- | ---: | ---: | ---: |
| 提交到 GPU 开跑延迟 (`sop - sub`) | ~700 µs（同次启动实测 `AnnibaleGPU` 内核平均 1,202–4,273 µs） | **< 50 µs (P99)** | **RB0 `CP_NOP` P50 16.29 µs / P99 36.29 µs**；**Split-TTBR `CP_MEM_WRITE` P50 35.17 µs / P99 40.92 µs / max 48.29 µs**（160 MHz 即达标 ✅） |
| 用户态 SPSC → 内核投递 (`feed - sub`) | N/A（受 `gGPULock` 串行阻塞） | **< 5 µs (P50)** | **P50 0.16–0.54 µs / P99 1.08–3.12 µs**（节流 AO/freq 采样后提速 >3× ✅） |
| 活跃期每帧提交 syscall 次数 | >= 1 / submit | **0 (轮询窗内)** | **100.00% 0-syscall**（`a830_poll_us=5000`，2,000 次 `CP_MEM_WRITE` 0 次 doorbell）✅ |
| Split-TTBR0/TTBR1 硬件页表隔离 | 单 TTBR0 (`TCR=0x803519`, `TTBR1=0`) | **CB0 双 TTBR (`0xB5193519`)** | **实机回读 `TCR=0xB5193519`, `TCR2=0x38071`, `TTBR1=0x8d4070000`, `FSR=0`** ✅ |
| UBWC 5.0 GPU 编码 → DPU 12.0 双管直出 (`x=603`) | 线性直出（无硬件压缩） | **双管零错直出 + 平滑回退** | **49,856/49,856 tile 真实 GPU A2D UBWC 5.0 编码，VIG0/VIG1 `taken=1`, `ubwc_err=0/0`, `dpu_fsr=0`, 退出零回退拷贝恢复 SpringBoard** ✅ |
| CPU 单次 draw / dispatch 录制耗时 | `annibalemetal` 同机基线 `SpringBoard` flush **668–982 µs** / `backboardd` flush **1,182 µs** (encode 2,795 µs) | **< 1.5 µs** | **Phase 2 原生 `A830DirectMetal.bundle`（全量 Gen8 `nm_air` + 64B Bindless + Format-v3 缓存）真机端到端 100 次 Compute `MTLCommandBuffer` 平均 73.01 µs / min 61.79 µs / max 79.33 µs**（快 9×–16× ✅；Host `-O3` 录制 6.89 ns/draw） |
| 120 Hz 全屏单层显示功耗 | ~0.155 W (线性) | **~0.075 W (UBWC 5.0)** | _DPU UBWC 5.0 零错通路已闭环，待电源计 A/B 读数_ |
| 120 Hz 桌面滑屏 P95 / 综合帧率 | 基线 10 手势 `83.7 fps`（P95 `32.64 ms`）；Phase 1 无锁底盘 `AnnibaleMetal` `99.7 fps`（P95 `17.44 ms`, P99 `37.61 ms`, `>17.5ms 5.0%`, `tl: L=4`） | **> 100 fps / P95 < 16.67 ms** | **Phase 12 (`v0.3.15` + Arch Batch 1 + IdleFix) 实测 `112.9 fps`（+13.2 fps vs 原厂，AppLib `108.9 fps`，Home2 `116.4 fps` 峰值 `117.8`，`p95=15.95 / p99=18.07 / max=33.34 ms`，`>17.5ms 1.4%`，`ready->done` P99 `4.43 ms`，`tl: L=0` / `tl: f=0` / `0x049b=0` / 3× 空载休眠唤醒 0 卡死 ✅）**；另真实 `QuartzCore` `1206×2622` 合成达 `335.9–435.1 fps`（`0/180` 跨拍 `< 8.33 ms` ✅） |
| `nm_gpubench` 综合吞吐 | _待采_ | **全面领先** | _待 M4 实测_ |

### 2026-12-29 Stage 2 真机实测明细（`a830_llcc=1 a830_direct=1 adreno8_preempt=1`）

| 场景 | 配置 (`poll_us` / `ifpc` / `notify` / GX 频率) | 样本数 | 0-Syscall 占比 | `feed - sub` (P50 / P99) | `sop - sub` (P50 / P95 / P99) | `eop - sub` (P50 / P99) | 结论 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | :---: |
| `CP_NOP` + sleep-test | `500 µs` / `ifpc=1` / `notify=0` / 160 MHz | 1,000 | 96.40% (36 db) | 1.70 / 32.04 µs | 34.04 / 43.58 / 264.67 µs | 48.58 / 294.17 µs | P95 达标；500 µs 轮询窗偏短触发 36 次唤醒 |
| `CP_NOP` + sleep-test | `5000 µs` / `ifpc=0` / `notify=0` / 342 MHz | 2,000 | 99.65% (7 db) | **1.50 / 5.62 µs** | **32.33 / 36.25 / 40.42 µs** | **39.21 / 49.08 µs** | **PASS (< 50 µs)** |
| `CP_MEM_WRITE` 实写回读 | `5000 µs` / `ifpc=0` / `notify=0` / 160 MHz | 1,000 | **100.00% (0 db)** | **1.75 / 5.66 µs** | **35.04 / 38.96 / 46.42 µs** | 51.17 / 62.17 µs | **PASS (< 50 µs, max 63.62 µs)** |
| `CP_MEM_WRITE` 耐久回读 | `5000 µs` / `ifpc=0` / `notify=0` / 160 MHz | 2,000 | **100.00% (0 db)** | **1.70 / 5.50 µs** | **37.04 / 38.75 / 48.12 µs** | 53.21 / 63.92 µs | **PASS (< 50 µs, SpringBoard 后台并行)** |
| `CP_NOP` 5K 耐久 | `5000 µs` / `ifpc=0` / `notify=0` / 160 MHz | 5,000 | 99.98% (1 db) | 1.83 / 14.41 µs | 36.79 / 70.29 / 77.21 µs | 51.33 / 92.62 µs | SpringBoard 启动期 RB0 抢占验证通过 |
| `CP_NOP` / `WRITE` (A/B) | `5000 µs` / `ifpc=0` / **`notify=1`** / 160 MHz | 1,000×2 | 97.6–98.6% | 1.66–1.87 / 23–28 µs | 38.6–38.8 / 41–42.5 / **26–36 ms** | 53–55 / **26–36 ms** | **重要实机发现**：开启 `CONTEXT_NOTIFY` 会填满共享 HFI MSGQ 引发 26–81 ms 反压 |

**真机关键工程结论**：
1. **必须保持热路径 `CONTEXT_NOTIFY = 0`（`notify=0`）**：Adreno 830v2 CP 在 `notify=0` 下依然每次自动将 `SOP/EOP` 硬件时间戳直写 DRAM（用户态 RO 零拷贝轮询），同时完全避免 GMU 向共享 HFI MSGQ 灌入 `TS_RETIRE` 导致的 26–81 ms 尾延迟反压。
2. **默认自适应轮询窗调优至 `5 ms`（`gAdaptivePollNs = 5000000`）**：相对 `500 µs` 将活跃期 0-syscall 占比由 `96.40%` 提升至 `100.00%`，`sop - sub` P99 由 `264.67 µs` 压降至 **`40.42–46.42 µs`**（即使在最低 160 MHz GX 频率下亦稳过 `< 50 µs` 门禁）。
3. **两项内核真机缺陷已定位并在源码修复**：
   - `00-fix-mc-ce-neon-clobbers.patch`：修复 Apple LLVM 17 编译 `mc_ce_sha512_compress` 时因 `#ifdef KERNEL` 隐藏 `"v0".."v4"` clobber 导致的 `minicrypto: sha384 self-test failed` panic（已于 CI Run #10/#11 原生内核零 hack 验证通过 ARMv8/v9 CE 自检）。
   - `AnnibaleGPULock()`/`AnnibaleGPUUnlock()` + `a830_k90_slot_release` 保活复用：冷路径（`CREATE_CONTEXT`/BO SMMU 映射）与旧 `AnnibaleGPU` 共享 `gGPULock`，消除 SpringBoard 并行启动时的 HFI 128 `unrelated HFI ACK` 竞态；释放槽位时等待 EOP/idle 后保持 `CONTEXT_REGISTERED` 复用，避免零提交上下文 `HFI 129` 触发 GMU `EcpUpdateCtxInfo`（热路径 SPSC feeder + GMU doorbell 仍保持 100% 无锁）。

### 2026-12-29 Stage 3（Split-TTBR0/TTBR1）& Stage 4（UBWC 5.0 DPU 12.0 `x=603`）真机实测明细

#### Stage 3（`a830_split_ttbr=1`，CB0 `kgsl-smmu@3da0000`）
- **SMMU 硬件寄存器实机回读**（步骤 14 / 16 / 23 执行后持续保真）：
  - `CB0 TCR2 (0x3dc0010) = 0x38071`，`CB0 TCR (0x3dc0030) = 0xB5193519`（`T0SZ=25, T1SZ=25, EPD1=0`）
  - `CB0 TTBR1 (0x3dc0028/2c) = 0x8d4070000`（非零内核全局页表），HWSCHED `context 1/2` 全部 idle 通过且 `FSR == 0`。
- **开启 Split-TTBR + Stage 1~4 全开时的延迟复测（160 MHz，2,000 次样本）**：
  - `CP_MEM_WRITE`（独立态，0-syscall **100.00%** / 0 doorbell）：`feed - sub` P50 `1.75 µs` / P99 `5.41 µs`，`sop - sub` **P50 `35.17 µs` / P95 `36.38 µs` / P99 `40.92 µs` / MAX `48.29 µs`**（2,000/2,000 全样本 `< 50 µs` ✅）。
  - **RB0 合成器优先队列 `CP_NOP`（`--compositor --sleep-test`，v11 节流 feeder，SpringBoard 并行）**：0-syscall **99.95%**（1 次唤醒 doorbell），**`feed - sub` P50 `0.16 µs` / P95 `0.62 µs` / P99 `3.12 µs`**，**`sop - sub` P50 `16.29 µs` / P95 `35.75 µs` / P99 `36.29 µs`**（`eop - sub` P50 `32.67 µs` / P99 `50.92 µs` ✅）。

#### Stage 4（`a830_ubwc5=1`，SM8750 DPU 12.0 双管 `VIG0`+`VIG1` `1206×2622 → 578+578×2510`, `splitX=603`）
| 测试模式 (`a830-ubwc5-probe-arm64e`) | 数据来源与 UBWC 5.0 硬件元数据 | DPU 12.0 硬件回读 (`VIG0`/`VIG1` + `CTL0` + `INTF1`) | 结论 |
| --- | --- | --- | :---: |
| `--mode linear`（对照基线） | CPU 线性 `1206×2622` 切缝图 (`sid=266`, `bpr=4928`, `alloc=12,926,976B`) | `SwapEnd+SwapWait` 走原版 `fb_direct` 线性直出成功 | **PASS** |
| `--mode clear`（CPU UBWC 5.0） | CPU 写入 `0x01`/`0x0d` 快清元数据棋盘（`tile37` 跨 `x=603`） | `taken=1`, `intf1 +1/+2`, `fmt=0x800237ff`, `op0=0x80000001`, `op1=0x80000011`, `ctrl=0xC0000000`, `fetch=0xC0087`, **`vig0_ubwc_err=0`, `vig1_ubwc_err=0`, `dpu_fsr=0`** | **PASS** |
| `--mode gpu-solid`（GPU A2D 纯色） | Adreno 830v2 50-dw A2D `SOLID_COLOR` → UBWC 5.0，精准写出 **`49,856 / 49,856`** 个 `16×4` tile (`0x31`) | `VIG0/VIG1` 共基址 `src0=0x82019000` / `src2=0x82004000`, `taken=1`, `intf1 +2/+2`, **`vig0_ubwc_err=0`, `vig1_ubwc_err=0`, `dpu_fsr=0`** | **PASS** |
| `--mode gpu-seam`（**GPU→DPU 端到端 `x=603` 切缝**） | Adreno 830v2 55-dw A2D `LINEAR → UBWC 5.0` 真实硬件压缩 `x=602` 品红 \| `x=603` 青色 + 45° 对角线：`49,856` tile 全部落盘，`row0 tiles[34..41] = 33 33 31 37 33 33 31 37`（跨 `x=603` 的 `tile37` 编码为 `0x37` 多色压缩块） | 连续 3 次翻转全部 `taken=1` (`intf1 +3/+3/+3`, 120 Hz), `vig1 xy=0x25b (603), skip=11`, **`vig0_ubwc_err=0`, `vig1_ubwc_err=0`, `dpu_fsr=0`, `ctl_flush=0`**；`unbind` 后无缝恢复 SpringBoard `fb_direct`（后续 55/54/52/75 帧 `0` 次回退拷贝路径） | **PASS** |

### 2026-12-30 Phase 0a & 0b 全本机 Linux 交叉编译与 M2 原生 Metal 真机实测明细

> 全栈均在 **本机 Debian 13 (x86_64)** 完成构建与签名（0 macOS 宿主机、0 GitHub Actions、0 Flash 写入），直接 RAM 引导 REDMI K90 (`SM8750`, Adreno 830v2 `0x44050001`, iOS 26)。

| 验证项 | 本地构建产出（Debian 13） | K90 真机实测结果 | 结论 |
| --- | --- | --- | :---: |
| **Linux 编 K90 XNU 26 内核** | `/opt/unixnu-linux` (`clang-24` + `ld64-956.6`), 21 MiB, 增量 5s | 首启直入 SpringBoard + `A830DirectService Stage 2 live (poll_us=5000, caps=0xd)` + Split-TTBR `TCR=0xB5193519` | **PASS** |
| **纯静态 Mesa 26.3.3 `ir3` 冒烟** | `a830-ir3-smoke-arm64e` (11 MiB, `CTR_COUNT=0`, 0 `@try`) | Oryon 真机 12 ms 编出 64 条 A830 Gen8 ISA (`max_waves=16, double_threadsize=0, spill=0, early_preamble=1`) | **PASS** |
| **实编 `ir3` Compute 真机执行** | `a830-compute-probe-arm64e` (11 MiB, 0 Vulkan/Gallium/LLVM) | `1,024` 元素：编译 3.43 ms，`sop-sub=406.29 µs`，**1,024/1,024 精确匹配**；**`65,536` 元素**：编译 **1.76 ms**，`sop-sub=57.33 µs` / `eop-sub=159.83 µs`（GPU 实算 102.5 µs），**65,536/65,536 精确匹配** | **PASS** |
| **原生 `A830DirectMetal.bundle`** | `A830DirectMetal.bundle` (11 MiB `arm64e PAC00`, `ld64.lld-24` + `sign_macho_4k.py`) | iOS 26 `Metal.framework` 契约全通 (`_MTLDevice=1`, `MTLDevice=1`, `MTLDeviceSPI=1`)；实编苹果 MSL→AIR→NIR→静态 `ir3` PSO (**15.33 ms**, wave=64)；**4,096/4,096 精确匹配 (`dst[0]=0xa8300300`)**；连续 **100 次 `MTLCommandBuffer` 平均 96.89 µs (min 82.12 µs, max 124.08 µs)**，exit 0 (178 ms) | **PASS** |

### 2026-12-30 Phase 1（`AnnibaleGPU` 无锁化 `05-a830-annibale-fastpath.patch`）120 Hz SpringBoard A/B 真机实测

> **严格对照条件**：同一份本地 Linux 编译的 XNU 26 内核二进制（SHA-256 `b84e2587...`），两次实验间完整冷重启，启动参数除对照组开关（Run A: `a830_fastpath=0 fb_pri=0` vs Run B: `a830_fastpath=1 fb_pri=92`）外完全一致（`touch_lat=1 gpu_io_log=1 fb_hz=120 fb_ca_hz=120 fb_direct=1 adreno8_preempt=1 adreno8_inflight=4 a830_llcc=1 a830_direct=1 a830_split_ttbr=1 a830_ubwc5=1`），使用 `/annibale/bin/anntouch` 自动回放完全相同的 **10 组高频手势**（6 组桌面翻页 + 2 组 Spotlight 高斯模糊下拉/收起 + 2 组 Today View 滑动）。

| 实测指标 | Run A 基线 (`a830_fastpath=0`) | Run B 换底盘 (`a830_fastpath=1 fb_pri=92`) | 变化幅度 |
| --- | ---: | ---: | ---: |
| `tl: L`（`>= 2 ms` 内核锁堵次数 / 峰值） | `34` 次 / `7,985 µs` | **`0` 次 / `0 µs`** | **`-100%`（清零）** |
| `backboardd` `submit` 锁排队 (P95 / P99 / max) | `159 / 807 / 2,197 µs` | **`0 / 0 / 6 µs`** | **峰值降 `366×`** |
| `backboardd` `submit` 持锁耗时 (P50 / P95 / P99) | `999 / 2,058 / 2,552 µs` | **`4 / 11 / 20 µs`** | **P50 快 `250×`** |
| `backboardd` `submit` 总耗时 (P50 / P95 / P99) | `1,029 / 2,169 / 2,833 µs` | **`19 / 255 / 844 µs`** | **P50 快 `54×` / P95 快 `8.5×` / P99 快 `3.4×`** |
| 全进程 `submit` 总耗时 (P50 / P95) | `677 / 1,992 µs` | **`16 / 237 µs`** | **P50 快 `42×`** |
| `backboardd` 64-flush 窗口均值 (中位 / 最小 / 最大) | `1,045 / 629 / 2,351 µs` | **`79 / 50 / 210 µs`** | **中位快 `13.2×` / 峰值快 `11.2×`** |
| `backboardd` `tl: mt` flush 均值 / 峰值 (`n=1,258`) | `1,119.3 / 14,174 µs` | **`97.7 / 7,015 µs`** | **均值快 `11.5×`** |
| 120 Hz 10 手势平均帧率 | `83.7 fps` | **`89.4 fps`** | **`+5.7 fps`** |
| 120 Hz 10 手势帧间隔 P50 / P95 / P99 | `8.76 / 32.64 / 53.12 ms` | **`8.46 / 24.08 / 43.56 ms`** | **P95 `-26.2%` / P99 `-18.0%`** |
| 120 Hz 掉拍占比 (`> 9.5 ms`) | `40.2%` | **`31.9%`** | **`-8.3 pp`** |

**Phase 1 关键真机工程发现**：
1. **严格两级无嵌套锁 DAG**：per-client `fClientLock`（保护 `fBuffers[]`/`fQueues[]`）与全局 `gGPULock`（保护 `adreno8_gpu_space`/`fKept[]`/`fLeft[]`/`gGPUClients[]`）**严禁互相嵌套**，`context_slot_mtx[0..15]`、`adreno8_hfi_mtx`、`adreno8_unit_mtx` 作为叶子锁；`MiniIOSurfaceDrawn()`、`kMsmWaitFence`、`kMsmGemCpuPrep` 与 `submitFast()` 全部无锁直查原子完成的 fence。
2. **提交前非阻塞 Touch-Boost 调频（`annibale_cpufreq_touched()` + `annibale_gpu_speed_prepare()`）**：初次实测发现若只在提交后尝试 `adreno8_speed_tick_now()`，首个重手势（`MercuryPosterExtension`）仍会被压在 `160 MHz` 触发 `118–236 ms` 尾峰；改为提交前非阻塞 `TryLock` 检测触摸/负载升频并锁外等待短 `drainFence` 后，`backboardd` `submit` P99 直接从 `118,472 µs` 压降至 **`844 µs`**。
3. **直指下一阶段瓶颈**：内核 `gGPULock` 与提交阻塞已彻底清零（`tl: L = 0`，`backboardd` flush 均值 `97.7 µs`）；剩余的 `24 ms` P95 帧时已完全归因于旧用户态 `libannibalemetal.dylib` 的 Mesa Freedreno Gallium CPU 录制（`1,000–3,700 µs/cb`）以及线性纹理高带宽读写（`3.5–6.3 ms`）——直接印证 Phase 2~4（纯 C++20 Gen8 `air-to-nir` + `pm4-a830` + UBWC 5.0 RT 直出）是打穿 120 Hz `< 8.33 ms` P99 的决定性一步。

### 2026-12-30 Phase 2（全量纯 C++20 Gen8 `nm_air` + Format-v3 缓存 + 64B Bindless）K90 真机实测

> 全栈在本机 Debian 13 交叉编译与 4K 签名（`A830DirectMetal.bundle` 12 MiB `arm64e PAC00`，0 Gallium / 0 Vulkan / 0 `libLLVM` / 0 Rust / 0 `@try` / `CTR_COUNT=0`），在 Phase 1 无锁内核（`a830_fastpath=1 fb_pri=92`）上实测通过。

| 实测项 (`a830-metal-bundle-probe-arm64e`) | 冷编译耗时 | Format-v3 热缓存命中 | 实机验证结果 |
| --- | ---: | ---: | --- |
| Apple iOS 26 MSL Compute (`a830_metal_fma`, `wave=64`) | **4.79 ms** | **0.12 ms** (**40×**) | Gen8 64B Bindless UBO/SSBO + Errata #0~#6 门禁全通；**4,096/4,096 位精确匹配 (`dst[0]=0xa8300300`)** |
| Apple iOS 26 MSL Graphics VS+FS (`half4` + `dfdx/dfdy` + `texture2d` + `sampler`) | **4.03 ms** | **0.18 ms** (**22×**) | Errata #5 fp16 导数扩 fp32 + `nm_air_link_vs_fs()` VPC 链接 + 128B 对齐 VS/FS ISA BO 上传全通 |
| 连续 100 次 `MTLCommandBuffer` 零 Syscall Bindless Compute 提交 | — | — | **mean 73.01 µs · min 61.79 µs · max 79.33 µs**（较 M2 原型 `96.89 µs` 再提速 25%，总运行 329 ms exit 0） |

### 2026-12-30 Phase 3（纯 C/C++20 `pm4-a830` 3D/GMEM-IB2/YCbCr/UBWC5）& Phase 4（真实 Apple `QuartzCore` 120 Hz）K90 真机实测

> 全栈在本机 Debian 13 交叉编译与 4K 签名（`A830DirectMetal.bundle` 12 MiB `arm64e PAC00`，0 Gallium / 0 Vulkan / 0 `libLLVM` / 0 Rust / 0 `@try` / `CTR_COUNT=0`），在升级后的 `A830DirectService` DCVS 内核（`payload_phase4_dcvs.bin`，`anyFeederInflight()` 活跃让出 + Adreno 830 DCVS `160→1100 MHz`）上冷启复验全通。

#### Phase 3 全套 3D / GMEM / YCbCr / UBWC 5.0 回归（`a830-metal-bundle-probe-arm64e`，365 ms exit 0）
| 实测项 | 实机耗时 | 硬件验证结论 |
| --- | ---: | --- |
| Bindless Compute (`4,096` 元素 + 100 次提交) | 单次 `91.08 µs`（min `42.21 µs`） | `mismatches=0/4096 (dst[0]=0xa8300300)` **PASS** |
| 3D Triangle SYSMEM (`256×256`) | `111.92 µs` | `bg=204,51,26,255 fg=32,64,255,255` **PASS** |
| 3D Triangle GMEM (`1024×640`, 2×2-tile IB2) | `188.71 µs` | `bg=204,51,26,255 fg=32,64,255,255 tile11=64,255,32,255` **PASS** |
| 2-Pass GMEM Render-to-Texture + `dfdx/dfdy` | — | `px(BGRA)=64,128,128,255` **PASS** |
| YCbCr 420v (`500`) 2-Plane 零拷贝 IOSurface | — | `px(BGRA)=128,128,200,255` **PASS** |
| 3D RT (`1206×2622`) → A2D UBWC 5.0 硬件压缩 | `902.79 µs` | `ok=1, linBGRA=128,191,64,255` **PASS** |

#### Phase 4 真实 Apple iOS 26 `QuartzCore.framework` `CARenderer` 120 Hz A/B（`bench/quartzcore_120hz_probe_ios.mm`）
> **场景**：直接驱动 iOS 26 原生 `QuartzCore` `CARenderer` + `CALayer` 合成树（24 个圆角图标 + 3 层半透明毛玻璃卡片 + `CAGradientLayer` + `CAShapeLayer`，K90 原生 `1206×2622` 屏分辨率，`107 draws/pass`，`c0=BGRA8` + `c1=RGBA16Float memoryless` 共 12 Bpp + FB-Fetch），每组 60 帧预热 + 180 帧实测，并逐点核对 9 个采样像素 BGRA 保真度。

| 实测批次 | 后端栈 | 首帧耗时 | 平均帧时 (CPU / GPU) | 帧率 | P50 / P95 / P99 / Max | 跨拍 (`>8.33 ms`) | 像素保真 |
| --- | --- | ---: | ---: | ---: | ---: | :---: | :---: |
| **Run 1（常态）** | `AnnibaleMetal (Gallium)` | `93.16 ms` | `3.18 ms` (`1.02 / 2.16`) | `314.2 fps` | `3.10 / 3.68 / 3.94 / 5.00 ms` | `0/180` | 基准 |
| **Run 1（常态）** | **`A830DirectMetal`** | **`39.31 ms`** | **`3.05 ms` (`0.67 / 2.39`)** | **`327.7 fps`** | `3.03 / 3.79 / 3.88 / 4.30 ms` | **`0/180`** | **`9/9 (Δ<=1)`** |
| **Run 1（常态）** | **`A830Direct+UBWC5`** | **`15.85 ms`** | **`2.83 ms` (`0.72 / 2.11`)** | **`353.2 fps`** | **`2.75 / 3.09 / 3.95 / 4.92 ms`** | **`0/180`** | **`9/9 (Δ<=1)`** |
| **Run 2（高载/稳态）** | `AnnibaleMetal (Gallium)` | `90.25 ms` | `6.85 ms` (`2.29 / 4.56`) | `145.9 fps` | `6.54 / 8.33 / 8.56 / 9.11 ms` | `9/180` | 基准 |
| **Run 2（高载/稳态）** | **`A830DirectMetal`** | **`48.82 ms`** | **`3.86 ms` (`0.97 / 2.89`)** | **`259.0 fps`** | `3.78 / 4.76 / 5.07 / 5.16 ms` | **`0/180`** | **`9/9 (Δ<=1)`** |
| **Run 2（高载/稳态）** | **`A830Direct+UBWC5`** | **`16.11 ms`** | **`2.98 ms` (`0.79 / 2.19`)** | **`335.9 fps`** | **`2.84 / 3.53 / 3.57 / 4.00 ms`** | **`0/180`** | **`9/9 (Δ<=1)`** |
| **峰值频率（1100 MHz）** | **`A830DirectMetal`** | **`11.77 ms`** | **`2.30 ms` (`0.78 / 1.52`)** | **`435.1 fps`** | **`2.29 / — / 2.52 / 2.55 ms`** | **`0/180`** | **`9/9 (Δ<=1)`** |

**Phase 4 关键实机工程突破**：
1. **12 MiB GMEM 4-Tile 原生布局 (`nmv2_pm4_encoder.c`)**：为 `rt_pixels > 1,048,576` 引入 Adreno 830 `96×32` 对齐大块表，真实 QuartzCore `1206×2622` 12 Bpp (`BGRA8` + `RGBA16F memoryless`) 由 `960×512`（12 tile）收敛至 **`1248×672`（`9.61 MiB <= 10.27 MiB`，1×4 共 4 tile）**；同时在 GMEM 模式的 `NMV2_BARRIER_FB_FETCH` 中跳过多余的 UCHE→DRAM `EV_CACHE_CLEAN`。
2. **单录 GMEM IB2 + FB-Fetch 自重定位 (`pm4_a830_cabi.cpp` & `A830DirectMetal.mm`)**：对含 framebuffer fetch 与 subpass scissor（`<= 16` tiles）的 Pass 启用单录 GMEM IB2，通过 `segment_index = UINT32_MAX` 自重定位补丁直写 IB2 内 fb-fetch 描述符 VA，使实机 `segs/p` 从 `8.00 → 1.00`，`ib1` 从 `277,817 dw → 845 dw`（**329× 瘦身**），`pm4` CPU 编码从 `4,946 µs → 344–385 µs`（**13× 提速**，A/B 实测完胜 4-tile 内联裁剪方案 1.89×）。
3. **内核 DCVS 闭环与 Feeder 活跃让出 (`A830DirectService.cpp`)**：`a830_feeder_thread` 在 `anyFeederInflight()` 期间保持活跃让出（消灭 50 ms 睡眠停顿），并按 19.2 MHz AO 刻度回写 `adreno8_retired_total` 与触发 `annibale_gpu_speed_tick_now()`，使 Adreno 830 GX 频率随负载平滑拉升至 `832–1100 MHz`。
4. **主上下文单调 Fence 与双半围栏 16 MiB Arena (`A830DirectMetal.mm`)**：`A830DirectMetalDevice` 维护跨队列单调 `_primaryNextFence` 并与 `_stat->done_fence + 1` 取极大值，根除多队列复用主上下文时的 fence 回绕别名（彻底消除 `A830Direct+UBWC5` 的 68–168 ms 队列积压排空尖峰）；双半围栏 16 MiB Scratch/IB Arena + per-encoder 256 KiB 无锁切片使 `commit=0 µs`、`ibCopy=11–14 µs`。

### 2026-12-30 Phase 7（NativeMetal v59 编译器 + SYSMEM Turbo + 全引擎 SM8750 UBWC 5.0 离屏 RT）K90 真机实测

> **离线先行零打地鼠**：先在本地 Linux 一次性通过三大离线门禁（Gate 1：19/19 Host ASan/UBSan + 6-patch；Gate 2：Host 47-Pass App Library 合成门禁 `ib1=25,405 dw, ccuCntl=1 (was 47+), WFI=17 (was 90+), ucheInv=15 (was 45+)` + Linux `arm64e` 交叉编译与 GPU-002 硬门禁；Gate 3：5 秒 XNU 内核增量构建），随后单次 RAM 引导 K90 首启即通过 **23/23 像素/UBWC 5.0/47-pass/v59 真机回归（304 ms，0 SMMU fault）** 与 **SpringBoard + backboardd 10-gesture 120 Hz A/B**。

#### 10-Gesture 120 Hz 真机 A/B 对比（`SpringBoard + backboardd`，1206×2622）
| 实测指标 | Phase 6d (`A830Direct`) | **Phase 7 Final (`A830Direct`)** | Arm A (`AnnibaleMetal`) | Phase 7 相对 Phase 6d 改善 |
| --- | ---: | ---: | ---: | ---: |
| **综合 10-gesture 帧率** | `79.4 fps` | **`85.4 fps`** | `99.7 fps` | **`+6.0 fps`** |
| **帧间隔 `p50` / `p95`** | `10.96 / 21.20 ms` | **`9.01 / 19.78 ms`** | `8.35 / 17.56 ms` | **`p50 -1.95 ms`** |
| **重度跨拍 (`>17.5 ms`)** | `13.9%` | **`6.8%`** | — | **`-51%`（腰斩）** |
| **App Library (`G0/2/4/6/8`) 均值 / 稳态 G2·G4·G6** | `63.0 fps` (`60.8/59.0/66.1`) | **`71.6 fps` (`77.7/78.0/76.7`)** | `92.1 fps` | **`+8.6 fps`（稳态 `+15 fps`）** |
| **App Library `b->s`（CPU+调度）** | `6.04 ms` (`p50 5.73`) | **`4.79 ms` (`p50 4.41`, G2/4/6 `3.76–4.12`)** | `3.69 ms` (`p50 2.43`) | **`-21%`（稳态 `-30%`）** |
| **App Library `s->r`（GPU 耗时）** | `8.54 ms` (`p50 8.85`) | **`6.97 ms` (`p50 7.24`, G2/4/6 `6.57–6.80`)** | `5.36 ms` (`p50 5.61`) | **`-18%`（`-1.6~1.9 ms`）** |
| **Home 桌面 (`G1/3/5/7/9`) 均值** | `90.0 fps` | **`95.0 fps` (`G1 96.0 / G3 97.1`, `p50 8.39 ms`)** | `104.7 fps` | **`+5.0 fps`** |
| **Home `b->s` / `s->r`** | `2.64 / 4.68 ms` | **`2.34 / 3.91 ms`**（`b->s` 反超 Arm A） | `2.38 / 2.97 ms` | **`b->s -11%` / `s->r -16%`** |
| **23 项真机像素/UBWC5/47-Pass/v59 回归** | — | **`23/23 PASSED` (304 ms)** | — | **首启零错全过** |
| **SMMU Faults / `client refused` / 画面检查** | `0 / 0` / 干净 | **`0 / 0` / 前后截屏 100% 干净 (`HUD 120/120, P99 5.1ms`)** | `0 / 0` | **零错** |

**Phase 7 关键架构交付与硬件定律**：
1. **整块合入 NativeMetal v59 NIR/IR3 编译器优化 (`compiler/air2nir/nm_air/src/ir3_v59_opt.inc` + `ir3_pipeline.cpp`)**：完整合入循环强度削减、RO `ine` 守卫展平、4× 部分展开、不相交 `ior→iadd`、24-bit 地址 `imul`、循环 SFU 下沉、RO SSBO 窄化+UBO 提升及 `nir_opt_idiv_const(32)`，保留全部 Gen8 Errata #0~#6。
2. **SYSMEM Turbo + Dirty-RT 精确 `RB→TPL1` 依赖追踪 (`nmv2_pm4_encoder.c` + `A830DirectMetal.mm`)**：跟踪 `SYSMEM_CARVEOUT_READY` 跳过 SYSMEM→SYSMEM 冗余 CCU/WFI 排空；按 Mesa 26.3.3 `tu_clear_sysmem_attachment` 精简 SYSMEM A2D Clear 同步（仅 `CCU_CLEAN_COLOR + CCU_INVALIDATE_COLOR`，零 UCHE wipe/WFI/WMW）；按 Dirty-RT 集合仅在跨 Pass 采样刚写过的 RT 时于 Pass 外插一次 `RB→TPL1` 屏障，使 47-Pass App Library 单 CB 从 `ccuCntl=47+ / WFI=90+ / ucheInv=45+` 压至 `1 / 17 / 15`。
3. **全四硬件引擎 SM8750 UBWC 5.0 离屏 RT (`descriptors_a830.cpp` + `nmv2_pm4_encoder.c` + `pm4_a830_cabi.cpp` + `A830DirectMetal.mm`)**：严格对齐 Mesa 26.3.3 `fd6_layout.c` 瓦片步距（`cpp=4 → 256B`, `cpp=8 → 512B`, `cpp=16 → 1024B`、`SWAP_WZYX`、`a2d COPY=0`）打通 3D RB MRT、GMEM Resolve（含 edge-tile CP_BLIT）、TPL1 `DW0..8` 与 A2D Clear/Blit；默认启用私有离屏 UBWC 5.0 RT（`BGRA8/RGBA8/RGB10A2/RGBA16F/R32/RG32/RGBA32`，`>=32×32`，带 `_ubwcNeedsClear` 复用安全快清守卫与 `A830_DISABLE_UBWC5=1` 回退开关），叠加 16 项引用计数 IOSurface BO LRU 缓存与 `newBufferWithBytes:` 零冗余 `bzero`。
4. **明确 Phase 8 冲刺 100+ fps 的最后两块增量**：(a) 将 `A830DirectMetal` `-commit` 对 `IOSurface` 写操作的同步 `scheduled_fence` 等待下沉为内核 `SurfaceFence` 异步追踪，直接压掉 `b->s` 剩余 ~1.7 ms；(b) 为 GMEM 补齐 HW VSC + LRZ 并将 `A830DirectService` DCVS 改为零停顿窗口，结合全进程 `a830_metal=1` 消除跨驱动 `tl: L` 与 `s->r` 剩余 ~1.3 ms。

### 2026-12-30 Phase 8（异步 `SurfaceFence` + 精确零停顿 DCVS + Gen8 `A8XX` HW LRZ + 全系统 `kern.a830_metal=1`）K90 真机实测

> **离线先行零打地鼠**：先在本地 Linux 一次性通过三大离线门禁（Gate 1：19/19 Host ASan/UBSan + 6-patch；Gate 2：47-pass 合成门禁 `ucheClean=2`（从 `15` 降到 `2`，全部 13 处纯 `RB→TPL1` 屏障 0 冗余 UCHE 刷回）+ `test_phase8_async_surface_fence_and_lrz` + Linux `arm64e` 交叉编译 0 禁用库/0 `@try`/`CTR_COUNT=0`；Gate 3：6 秒 XNU 内核增量构建），在 K90 全系统 `kern.a830_metal=1` 上一次性通过 **25/25 像素/UBWC5/HW-LRZ/Blit 真机回归（314 ms，0 SMMU fault）** 与 **10-gesture 120 Hz A/B**。

#### 全系统 `kern.a830_metal=1` 10-Gesture 120 Hz 真机 A/B 对比（`SpringBoard + backboardd + WidgetRenderer + MercuryPosterExtension`，1206×2622）
| 实测指标 | Phase 6d (`A830Direct`) | Phase 7 (`metal=2`) | **Phase 8b (`metal=1` 全系统)** | Arm A (`AnnibaleMetal`) | Phase 8b 相对基线 |
| --- | ---: | ---: | ---: | ---: | --- |
| **综合 10-gesture 帧率** | `79.4 fps` | `85.4 fps` | **`94.7 fps`** | `99.7 fps` | **`+9.3 fps` vs P7 (`+15.3` vs P6d)** |
| **帧间隔 `p50` / `p95`** | `10.96 / 21.20 ms` | `9.01 / 19.78 ms` | **`8.47 / 16.91 ms`** | `8.35 / 17.44 ms` | **`p95` 反超 Arm A `-0.53 ms`** |
| **重度跨拍 (`>17.5 ms`)** | `13.9%` | `6.8%` | **`4.6%`** | `5.0%` | **反超 Arm A（较 P6d 降 3×）** |
| **App Library (`G0/2/4/6/8`) 均值** | `63.0 fps` | `71.6 fps` | **`82.7 fps` (`G6 87.9`, `p50 8.80 ms`)** | `92.1 fps` | **`+11.1 fps` vs P7 (`+19.7` vs P6d)** |
| **App Library `b->s` / `s->r`** | `6.04 / 8.54 ms` | `4.79 / 6.97 ms` | **`4.45` (`p50 3.80`) / `6.60 ms`** | `3.69 / 5.36 ms` | **双双再降 7%–8%** |
| **Home 桌面 (`G1/3/5/7/9`) 均值** | `90.0 fps` | `95.0 fps` | **`102.6 fps` (`G3 103.7`, `G5 103.2`)** | `104.7 fps` | **突破 100+ fps (`+7.6` vs P7)** |
| **Home `b->s` / `s->r`** | `2.64 / 4.68 ms` | `2.34 / 3.91 ms` | **`2.19` (`p50 1.57`) / `3.96 ms`** | `2.38 / 2.97 ms` | **`b->s` 稳压 Arm A (`p50` 快 26%)** |
| **`tl: L`（`>=2 ms` 内核锁堵）** | `2` (`16.8 ms`) | `3` (`22.0 ms`) | **`0` (`0 µs`)** | `4` (`6.71 ms`) | **清零反超 Arm A** |
| **Display `ready->done` `p95 / max`** | `— / 9.11 ms` | `— / 12.43 ms` | **`4.47 / 4.75 ms`** | `4.75 / 5.11 ms` | **反超 Arm A（-62% vs P7）** |
| **真机像素/硬件回归** | — | `23/23` (`304 ms`) | **`25/25 PASSED` (`314 ms`)** | — | **新增 #24 HW LRZ & #25 Blit 首启全过** |
| **SMMU Faults / `client refused` / 画面** | `0 / 0` / 干净 | `0 / 0` / 干净 | **`0 / 0` / 前后截屏 100% 干净 (`HUD 120/120, P99 5.1ms, 41/41/32°C`)** | `0 / 0` | **零错且待机 0% GPU @ 160 MHz** |

**Phase 8 关键架构交付与真机发现**：
1. **CL0 无锁异步 `SurfaceFence`（`abi/a830_ring_abi.h` + `A830DirectService.cpp` + `05-a830-annibale-fastpath.patch` + `A830DirectMetal.mm`）**：在生产者 Cache Line 0 内嵌 `pending_surf_cursor` + `pending_surf[4]`（严格保 `sizeof == 128`），`-commit` 写入 `pending_surf[4]` 后直接无锁推进 `write_idx` 零等待返回；内核 `MiniIOSurfaceDrawn()` 与 `A830DirectService` 跨槽依赖均无锁原子查表（配合 `FeederSlot::readers` 原子引用计数杜绝上下文销毁 UAF），将 Display `ready->done` 峰值从 `12.43 ms` 压降至 **`4.75 ms`**。
2. **精确零停顿 `adreno8_governor` DCVS 状态机（`A830DirectService.cpp` + `02-a830-direct-service.patch`）**：修复 Phase 7 中 `holdDrainForDcvs` 4 ms 超时导致持续锁在 `525–832 MHz` 的根因；直接调用 `annibale_gpu_speed_prepare()` + 非阻塞 `AnnibaleGPUTryLock()`，当 `want == cur` 时 **0 ms 停顿**，仅在真实升频窗口才以 18 ms 上限排空并切频，并持续刷新 `adreno8_speed_ticked` 防止伪空闲降频。
3. **32 虚拟 SPSC 槽复用 16 硬件槽 + 进程级 Arena + 全量 `MTLBlitCommandEncoder`（`A830DirectService.cpp` + `A830DirectMetal.mm`）**：升级 `kMaxFeederSlots = 32` 干净复用 `kMaxHwSlots = 16`（`backboardd` 独占 RB0 槽 0）；普通后台进程使用 `4 MiB IB + 8 MiB Scratch` 紧凑 Arena（`backboardd/SpringBoard` 保持 `16 MiB + 32 MiB`）；补齐全部 12 个标准 `MTLBlitCommandEncoder` 重载（含 `copyFromTexture:sourceSlice:sourceLevel:toTexture:destinationSlice:destinationLevel:sliceCount:levelCount:`），彻底根治首次全系统实测暴露的 `MercuryPosterExtension` 崩溃循环（热耗从 `86°C CAP` 降至 `41°C` 待机 `0% GPU`）。
4. **PM4 `RB→TPL1` 零冗余 UCHE Clean + Mesa 26.3.3 位精确 Gen8 `A8XX` HW LRZ（`pm4_a830_cabi.cpp` + `nmv2_pm4_encoder.c`）**：修正 `need_uche_c = ctx.cs_uche_dirty`（移除 `|| need_ccu_c`），47-pass App Library `ucheClean` 从 `15 → 2`（全部 13 处纯 `RB→TPL1` 屏障零 UCHE 刷回）；按 Mesa 26.3.3 精确落地 Gen8 `A8XX` 3-slice HW LRZ（`192×128` 1× 块、`fd_lrzfc_layout<A8XX> = 32,576→36,864 B`、`NMV2_EV_LRZ_CLEAR = 0x25` 及方向翻转/blend+zwrite/stencil/late-Z 自动降级），真机 Test #24 首启一次性通过。（同时核验确认 K90 12 MiB GMEM 对全屏 BGRA8 仅 2 tile、App Library 走 SYSMEM，HW VSC 延后以省无效 binning 开销。）
5. **Phase 9 终极冲刺目标（`94.7 → 100+ fps`）**：(a) 将已闭环的 **DPU 12.0 Scanout UBWC 5.0** 接入 `backboardd` 最终 `1206×2622` 显示 Swapchain，打掉剩余 ~1.0–1.2 ms GPU `s->r` 带宽差；(b) 引入 **PSO Draw-State 预烘焙与直出 PM4 编码**，压掉 AppLib ~1.3 ms CPU `b->s` 差；(c) 在 `nm_air` 补齐 Apple `imgBlk`（imageblock）参数 lowering 兼容 `cameracaptured`（当前可即时用 `kern.a830_metal=1` + `kern.a830_metal_procs="!cameracaptured"` 零崩溃部署）。

### 2026-12-30 Phase 9（`backboardd` Scanout UBWC 5.0 + PSO SDS 预烘焙零拷贝 PM4 + `nm_air` `imgBlk` & `MTLPipelineReflection` + 上游 `e46ed47` 同步）K90 真机实测

> **离线三门禁 + 上游同步先行**：同步可写内核构建树至 `hackios-xnu-kernel-redmi-k90-annibale` 最新 **`e46ed47`**（较 `v0.3.11` 新增 9 笔提交；主仓同步至 `ef24107`），全部 7 份 A830Direct 补丁零 fuzz 应用并通过本地 19/19 ASan/UBSan 宿主门禁、`build-m2-linux.sh`（0 禁用库/0 `@try`/`CTR_COUNT=0`）与 6 秒 XNU 增量构建；在 K90 真机一次性通过 **27/27 像素/UBWC5/HW-LRZ/PSO-SDS/imgBlk/Reflection 回归（213 ms，0 SMMU fault）** 与 **真正零排除全系统 `kern.a830_metal=1` (`procs=none`) 10-gesture 120 Hz A/B**。

#### 零排除全系统 `kern.a830_metal=1` 10-Gesture 120 Hz 真机 A/B 对比（`backboardd + SpringBoard + cameracaptured + WidgetRenderer + MercuryPosterExtension`，1206×2622）
| 实测指标 | Phase 8b (`metal=1`, 排除相机) | **Phase 9 Final (`metal=1` 全系统零排除)** | Arm A (`AnnibaleMetal`) | Phase 9 相对基线 |
| --- | ---: | ---: | ---: | --- |
| **综合 10-gesture 帧率 (`analyze_k90_ab`)** | `94.7 fps` | **`98.7 fps`** | `99.7 fps` | **`+4.0 fps` vs P8（距原厂仅 `1.0 fps`）** |
| **活跃帧 10-gesture 总帧率 / Home 桌面** | `103.3 / 111.2 fps` | **`106.7 / 113.0 fps`** | `106.5 / 111.9 fps` | **双双反超原厂 `AnnibaleMetal`** |
| **帧间隔 `p50` / `p95` / `>17.5ms`** | `8.47 / 16.91 ms` / `4.6%` | **`8.35 / 17.08 ms` / `4.5%`** | `8.35 / 17.44 ms` / `5.0%` | **`p50` 追平 120Hz 极限，`p95` 与掉拍反超原厂** |
| **App Library (`G0/2/4/6/8`) 均值 (`b->s` / `s->r`)** | `80.3 fps` (`4.52 / 6.71 ms`) | **`87.9 fps` (`4.15 / 5.64 ms`, `p50 5.16`)** | `92.2 fps` (`3.30 / 4.84 ms`) | **`+7.6 fps`，Scanout UBWC5 直砍 `-1.07 ms` `s->r`** |
| **Home 桌面 (`G1/3/5/7/9`) `b->s` / `s->r`** | `1.18 / 2.17 ms` | **`1.25 / 1.83 ms`** | `1.33 / 1.67 ms` | **`s->r -0.34 ms`，帧率反超至 `113.0 fps`** |
| **`tl: L` (`>=2 ms` 锁堵) / `backboardd tl: f`** | `0 (0 µs)` / `38` | **`0 (0 µs)` / `2` (`p50 2.21 ms`)** | `4 (6.71 ms)` / `580` (`p50 5.23 ms`) | **`tl: L` 清零、`backboardd` 同步等降 `99.7%`** |
| **Display `ready->done` `p95 / p99`** | `4.47 / 4.67 ms` | **`4.49 / 4.84 ms`** | `4.75 / 4.95 ms` | **持续反超原厂** |
| **DPU 12.0 Scanout UBWC 5.0 硬件状态** | linear | **`vig0_ubwc_err=0, vig1_ubwc_err=0, dpu_fsr=0`** | linear | **600+ 实时 120Hz 双管 UBWC5 零错直扫** |
| **真机像素/硬件回归 / SMMU Fault / 相机崩溃** | `25/25` / `0` / `7 aborts` | **`27/27 PASSED` (`213 ms`) / `0` / `0 aborts`** | — / `0` / `0` | **真正零排除全系统接管达成** |

**Phase 9 关键架构交付与真机发现**：
1. **`backboardd` `1206×2622` 主显示 Swapchain 零拷贝 UBWC 5.0 直扫（`A830DirectService.cpp` + `04-a830-dpu-ubwc5.patch` + `A830DirectMetal.mm`）**：`MiniIOSurface` 为显示连续 `PurpleGfxMem` 自动预留 `12,849,152 B`（保持 `info.allocSize = 12,753,408 B` 不变，GPU/DPU SMMU 均映射完整 `memory->getCapacity()`），移除热翻页 `IOSleep(16)` 并在每次 UBWC5→Linear 切换/退出/静默自动恢复 `SSPP_YSTRIDE1/UBWC_STATIC_CTRL/FETCH_CONFIG`；`A830DirectMetal` 通过 7 重安全门禁零每帧 ioctl 绑定（支持 `A830_DISABLE_SCANOUT_UBWC5=1`），实机连续 600+ 帧 `vig0/1_ubwc_err=0, dpu_fsr=0`，直接砍掉 App Library `s->r` **`-1.07 ms`** 与 Home `s->r` **`-0.34 ms`**。
2. **PSO `CP_SET_DRAW_STATE` 全量预烘焙 + 零拷贝直出 PM4 + 消除 11.5 KiB 每 Draw `memset`（`nmv2_pm4_encoder.c` + `pm4_a830_cabi.cpp` + `a830_pm4_batch_builder.hpp` + `A830DirectMetal.mm`）**：提取共享 `nmv2_pm4_emit_pso_immutable_a830()` 将 SP VS/FS + PVT_MEM + VPC/PC/GRAS/RB 链接 + MRT 全部 145 dwords 预烘焙进已有 4 KiB PSO BO（严格剔除 `SP_UPDATE_CNTL` / `SP_*_CONST_CONFIG`），47-pass×4 交替 PSO 帧 IB1 直降 **`-36.8%`（每次切换省 140 dwords）**；新增零拷贝 `nm_pm4_a830_emit_records_inprocess_borrowed()` 跳过平坦序列化拷贝；预烘焙纹理 64B TPL1 描述符与内联采样器、移除 `packStageBindless` 每 draw 11.5 KiB 全表 `memset(0)` 并加 `_vfdDirty` 守卫。
3. **`nm_air` Apple Compute `imgBlk` Lowering + 原生 Metal 26 `MTLComputePipelineReflection` / `MTLRenderPipelineReflection`（`air_metadata.cpp` + `air_to_nir.cpp` + `A830DirectMetal.mm`）**：解析 `"air.imageblock"` / `"air.imageblock_data_size"`，将 `air.get_imageblock_width/height`、`air.imageblock_data` 与 `air.write_imageblock_slice_to_texture_2d[_array]` 降至动态 SLM（复用 UBO slot 31 `vaTbl[96..99]` 零重编译），并基于 `NmAirReflection.bindings` 构建原生 Metal 26 `MTL*BindingInternal` 反射对象，根除 `cameracaptured` `UniKernelInternal` 断言崩溃，达成零排除全系统 `kern.a830_metal=1`。
4. **后续 Phase 10 可选收口项**：(a) 为 `cameracaptured` 3 支特定相机冷门内核补齐 `air.get_local_size.i16`、Adreno `atomic op=10` 及高复杂度 `H13FastBayerProc::huemap` 寄存器预算优化；(b) 将 App Library `b->s` 从 `4.15 ms` 继续压向 `~3.0 ms`（通过将 `A830Pm4BatchBuilder` 热录制进一步内联与减少 ObjC 消息派发），将 `analyze_k90_ab` 综合指标也彻底打穿 **`100+ fps`**。

### 2026-12-30 Phase 10（`EpochReclaimPool` + BO 池零 Miss + PM4 热路径打平 + 默认开启 `DPU 12.0 UBWC 5.0` 直扫 + `MetalPackStore`/`AirCompilerPool`）K90 真机实测 — **全面反超原厂 `107.5 fps`！**

> **离线全门禁**：本地 **23/23 ASan/UBSan 宿主门禁**（含 `X1EMetalPackCache`、`X1EAirCompilerPool`、`nm_air_cache_encode/decode_blob` 与 7 份 XNU 补丁幂等/回滚校验）与 `build-m2-linux.sh`（0 禁用库、0 `@try`、`CTR_COUNT=0`）100% 通过；在 K90 真机通过干净内存引导（零 Flash 写入、零 `bindfs` 热替换）完成全链路实测。

#### 零排除全系统 `kern.a830_metal=1` (`procs=none`) `Home2 ↔ AppLibrary` 10-Gesture 120 Hz 真机 A/B 对比（1206×2622）
| 实测指标 | Arm A (`AnnibaleMetal`) | Phase 9 (`metal=1`) | **Phase 10 Final (`A830Direct`)** | Phase 10 相对原厂 `AnnibaleMetal` |
| --- | ---: | ---: | ---: | --- |
| **综合 10-gesture 帧率 (`analyze_k90_ab`)** | `99.7 fps` | `98.7 fps` | **`107.5 fps`** | **`+7.8 fps`（全面反超原厂！）** |
| **活跃帧 10-gesture 总帧率** | `106.5 fps` | `106.7 fps` | **`112.4 fps`** | **`+5.9 fps`** |
| **App Library (`G0/2/4/6/8`) 均值 / 峰值** | `92.2 fps` | `87.9 fps` | **`103.8 fps`（峰值 `115.0 fps`）** | **`+11.6 fps` 强势打穿 100+ fps** |
| **App Library `b->s` / `s->r`** | `3.30 / 4.84 ms` | `4.15 / 5.64 ms` | **`1.64 / 5.56 ms`** | **CPU `b->s` 直砍 `-50.3%`（仅原厂一半）** |
| **Home2 (`G1/3/5/7/9`) 均值 / 活跃峰值** | `111.9 fps` (active) | `113.0 fps` (active) | **`110.1 fps`（活跃 `114.3` / 峰值 `117.0 fps`）** | **`b->s 1.17 ms` / `s->r 3.60 ms`** |
| **帧间隔 `p50` / `p95` / `p99` / `max`** | `8.35 / 17.44 / 37.61 / 75.36 ms` | `8.35 / 17.08 ms` | **`8.30 / 16.61 / 33.66 / 69.34 ms`** | **全分位全面领先原厂** |
| **重度跨拍 (`>17.5 ms`)** | `5.0%` | `4.5%` | **`4.0%`** | **掉拍率降 `20%`** |
| **`tl: L` (`>=2 ms` 锁堵) / `backboardd tl: f`** | `4 (6.71 ms)` / `580` | `0 (0 µs)` / `2` | **`0 (0 µs)` / `0 (0 µs)`** | **内核锁堵与 `backboardd` 同步等待双清零** |
| **Display `ready->done` `p95 / p99`** | `4.75 / 4.95 ms` | `4.49 / 4.84 ms` | **`4.54 / 4.75 ms`** | **持续优于原厂** |
| **DPU 12.0 Scanout UBWC 5.0 硬件状态** | linear | opt-in UBWC5 | **默认开启 `vig0/1_ubwc_err=0, dpu_fsr=0`** | **全系统默认零错直扫 + CPU 回退自动切换** |
| **`a830_pixreg` 27/27 冷 vs 热 (`MetalPackStore`)** | — | `213 ms` | **冷 `174 ms` → 热 `103 ms` (`-40.8%`)** | **多进程零 mmap `flock` 缓存闭环** |
| **SMMU Faults / `client refused` / `userabort`** | `0 / 0 / 0` | `0 / 0 / 0` | **`0 / 0 / 0`** | **全系统零崩溃零错误** |

**Phase 10 关键架构交付**：
1. **`EpochReclaimPool` + BO 池零 Miss + PM4 热路径打平（`523a4e5`）**：接入 `EpochReclaimPool<const void*, 8192>` 锁外批量释放、修复 BO 池标志归一化并扩容至 256 MiB / 384 槽、将 256 KiB Scratch Arena 提升至 CommandBuffer 级（锁次降 10×）、消除每 Draw 1.66 KiB 栈拷贝与稀疏 VFD/UBO `memcpy` 并以 `-O3` 编译 `liba830_nm_pm4_static.a` + `A830DirectMetal.mm`，直接将 App Library `b->s` 从 `4.48 ms` 压降至 **`1.45–1.64 ms`**。
2. **默认开启 `DPU 12.0 UBWC 5.0` 直扫 + `fb_planes=1` + CPU 合成安全兜底（`86dee03`）**：`04-a830-dpu-ubwc5.patch` 在 `a830_ubwc5=1` 下自动启用上游 `fb_planes=1`、支持 `MiniFramebufferPlanes.inc` 双管 UBWC 5.0 与 `A830_STAT_UBWC5_FORCE_LINEAR` 2 秒线性回退窗口，默认开启 `backboardd` Scanout UBWC 5.0 直扫且零闪烁零 `FSR`。
3. **直接复用 `Snapdragon-Hackintosh` 的 `MetalPackStore` + `AirCompilerPool` + `LargeStackWorker`**：原样引入 `X1EMetalPackCache.hpp` 与 `X1EAirCompilerPool.hpp`（零自研重复造轮子），补齐 `nm_air_cache_encode_blob` / `nm_air_cache_decode_blob` 自校验二进制编解码；全进程按 Seatbelt Tier A/B/C 自动选用零 mmap `flock` 扁平包（`backboardd/SpringBoard/cameracaptured` 共享 1,330 支 / 9.76 MiB，root 共享种子包 0644），4 worker 锁分片编译池支持无死锁 `VS || FS` 并发编译与 60 s 空闲回收 + `malloc_zone_pressure_relief`。

### 2026-12-30 Phase 11（Sole `A830Direct` 零旧驱动回退 + 全路径 `SDS` / A8XX `SUBPASS_SLICE_FENCE` / 12 MiB 单块 GMEM + VS-Only VPC 根治）K90 真机实测 — **`109.9 fps` & P99 砍半至 `18.33 ms`！**

> **纯 Sole-A830 冷启验证**：`root_a830_only.apfs` 完全清空 `/lib/AnnibaleMetal.bundle`，内核 `IOAcceleratorES` 唯一发布 `A830DirectMetal`（`metal=1 metal_native=1`、`vslots=64`、`bindfs` 内核直挂），本地 **23/23 ASan/UBSan 宿主门禁**（含 7 份 XNU 补丁零警告 apply/revert 校验）与 `build-m2-linux.sh`（0 禁用库、0 `@try`、`CTR_COUNT=0`）全绿后，经 `fastboot oem reboot-fastboot` 干净冷启 RAM 引导 K90 真机一次性通过全系统实测。

#### Sole `A830Direct` `Home2 ↔ AppLibrary` 10-Gesture 120 Hz 真机对比（1206×2622，零旧驱动回退）
| 实测指标 | Stock `AnnibaleMetal` | Phase 10 (`A830Direct`) | **Phase 11 Sole-A830** | Sole-A830 相对 Phase 10 / 原厂 |
| --- | ---: | ---: | ---: | --- |
| **综合 10-gesture 帧率 (`analyze_k90_ab`)** | `99.7 fps` | `107.5 fps` | **`109.9 fps`** | **`+2.4 fps` vs P10 / `+10.2 fps` vs 原厂** |
| **活跃帧 (`<50 ms`) 总帧率** | `106.5 fps` | `112.4 fps` | **`112.8 fps`** | **持续刷新纪录** |
| **App Library (`G01/03/05/07/09`) 均值 / 峰值** | `96.2 fps` | `103.8 fps` (`115.0`) | **`112.0 fps`（峰值 `117.7 fps`）** | **`+8.2 fps` vs P10 / `+15.8 fps` vs 原厂** |
| **Home2 (`G02/04/06/08/10`) 均值 / 峰值** | `103.5 fps` | `110.1 fps` (`117.0`) | **`113.3 fps`（峰值 `118.5 fps`）** | **`+3.2 fps` vs P10 / `+9.8 fps` vs 原厂** |
| **帧间隔 `p50` / `p95` / `p99` / `max`** | `8.35 / 17.44 / 37.61 / 75.36 ms` | `8.30 / 16.61 / 33.66 / 69.34 ms` | **`8.29 / 16.32 / 18.33 / 33.69 ms`** | **P99 `-45.5%`、max `-51.4%`（尾延迟腰斩）** |
| **重度跨拍 (`>17.5 ms`)** | `5.0%` | `4.0%` | **`1.8%`** | **`-55%` vs P10（较原厂降 64%）** |
| **`tl: L` / `backboardd tl: f` / Display `ready->done` `p99`** | `4` / `580` / `4.95 ms` | `0` / `0` / `4.75 ms` | **`0` / `0` / `4.59 ms` (`max 4.80`)** | **全链路零锁堵零同步等待** |
| **全系统稳定性 & DPU UBWC 5.0 画面** | linear | opt-in/default | **`0` HFI fatal / `0` SMMU fault / `0` `vig0/1_ubwc_err` / `0` `dpu_fsr`** | **`backboardd` + `SpringBoard` + `cameracaptured` + `iconservicesagent` 全程零错零闪烁** |

**Phase 11 关键架构交付与真机根因修复**：
1. **Sole `A830Direct` 零旧驱动架构 + 多 Surface 围栏 + 零闪烁 `DEFER_ACTIVE` UBWC 5.0（`abi/a830_ring_abi.h` + `kernel/scanout/a830_scanout_ubwc5.hpp` + `A830DirectService.cpp` + `01~06*.patch`）**：`IOAcceleratorES` 唯一发布 `A830DirectMetal`（`vslots=64`、`bindfs` 内核直挂、默认全开 LLCC/Direct/Split-TTBR/UBWC5/`fb_planes=1`）；`A830SubmitRing` 扩展至 16 槽 `pending_surf_ext` + 每槽 `A830SlotSurfaces`（8 读依赖 + 4 写发布 + `A830_SUBMIT_WAIT_ALL_READS`，仍严控单 16 KiB 页 `8448 B`）；新增 `A830_BIND_UBWC5_DEFER_ACTIVE` 与 `A830_SUBMIT_LINEAR_SCANOUT` 消除 UBWC5↔Linear 切换竞态闪烁。
2. **保留全路径 PSO `SDS` + Gen8 A8XX 原生 `SUBPASS_SLICE_FENCE` + 12 MiB 单块优先 GMEM（`nmv2_a830_regs.h` + `nmv2_pm4_a830.h` + `nmv2_pm4_encoder.c` + `pm4_a830_cabi.cpp`）**：GMEM 模式 `nmv2_pm4_emit_fb_fetch_barrier()` 升级为 Mesa 26.3.3 A8XX 原生 `DEBUG_LABEL (0x3f)` + `SUBPASS_SLICE_FENCE (0x36)` + `DEBUG_LABEL (0x3f)`（零全 GPU `WFI`、零 `CACHE_INVALIDATE7`、零 CCU flush）；`CP_SET_DRAW_STATE` 延后至 `fb_fetch` barrier 之后发射，并把 `DISABLE_ALL` 移出重放的 GMEM `IB2` 改由 `IB1` 在所有 tile 结束后统一清一次；`nmv2_pm4_plan_gmem()` 优先匹配精确 `1×1` 单 tile（避免 `192×192` 等小 3-MRT+DS 误拆多 tile）。
3. **根治冷启 `iconservicesagent` VS-Only PSO `HFI fatal 150` 死锁（`A830DirectMetal.mm` + `a830_pm4_batch_builder.hpp`）**：RenderBox 液态玻璃图标管线含 `fragmentFunction == nil` 的深度/模板 PSO；修复仅在 `hasVs && hasFs` 时调用 `nm_air_link_vs_fs` 导致 `SP_VS_OUTPUT_REG(0)=0` 与 `VPC_VS_CNTL.POSITIONLOC=0xFF` 卡死 Gen8 `VPC + HLSQ + BR_SP`（`RBBM_STATUS=0xfe1207`）的缺陷，并加装 VS-Only `POSITIONLOC=0` 防线与宿主回归测试。

### 2026-12-31 Phase 12（DPU UBWC 5.0 扫出根治 + Tier-1 全系统着色器闭环 + `v0.3.15` 基座对齐 + 热路径瘦身与空载休眠竞态根治）— **`112.9 fps`、`p95 15.95 ms`、`0x049b=0`！**

#### 阶段演进对照（K90 `Home2 ↔ AppLibrary` 10-Gesture 120 Hz，同口径 `analyze_k90_ab.py`）
| 实测指标 | Phase 11 (`v0.3.11`) | `v0.3.15 clean1` (`0x049b=0`) | `v0.3.15 arch1` | **`v0.3.15 idlefix`（终验定版）** |
| --- | ---: | ---: | ---: | ---: |
| **综合 10-gesture 帧率** | `109.9 fps` | `111.2 fps` | `111.4 fps` | **`112.9 fps`（840 步全 `<50 ms`）** |
| **AppLibrary 均值 / 峰值** | `107.3 / 109.5 fps` | `106.7 / 111.1 fps` | `106.4 / 110.0 fps` | **`108.9 / 110.6 fps`** |
| **Home2 均值 / 峰值** | `112.3 / 116.9 fps` | `115.2 / 117.2 fps` | `116.2 / 117.9 fps` | **`116.4 / 117.8 fps`** |
| **`p50 / p95 / p99 / max`** | `8.29 / 16.32 / 18.33 / 33.69 ms` | `8.28 / 16.22 / 18.06 / 45.32 ms` | `8.29 / 16.35 / 22.80 / 61.01 ms` | **`8.29 / 15.95 / 18.07 / 33.34 ms`** |
| **`>9.5 ms` / `>17.5 ms`** | `37.2%` / `1.8%` | `15.9%` / `1.4%` | `11.6%` / `1.8%` | **`12.9%` / `1.4%`** |
| **Display `ready->done` `p99 / max`** | `4.59 / 4.80 ms` | `4.44 / 7.31 ms` | `4.35 / 4.53 ms` | **`4.43 / 4.66 ms`** |
| **`unhandled HFI 0x049b` / `FAIL-FAST` / `GPU not done`** | `~200` / N/A / `0` | **`0` / `0` / `0`** | **`0` / `0` / `0`** | **`0` / `0` / `0`（含 3× 空载休眠压测）** |

**Phase 12 关键交付**：
1. **SM8750 DPU 12.0 UBWC 5.0 扫出黑块与闪屏根治（`a4e16c9`）**：修正 `REG_MDSS_UBWC_CTRL_2` (`0x3 → 0x4`) 与 `SSPP_SRC_UNPACK_PATTERN` (`0x03010002`)，补齐 `sid=2` 顶层表面 UBWC5 backing 并引入 5-write `fastAddrOnly` 稳态翻页，真机肉眼与寄存器双确认零闪屏、零错色、`vig0/1_ubwc_err=0`。
2. **Tier-1 全系统着色器闭环 + v59 AIR 特性 + 4 项运行时修复 + `v0.3.15` 基座对齐（`245b301`）**：合入 `MTLFunctionStitchingGraphSPI`（含 `EarlyReturnNode` 与 `controlDependencies`）、`simdgroup_matrix_8x8` + `simdgroup_async_copy_2d`（虚拟 32-lane `threadExecutionWidth`）、Mesa `nir_lower_atomics` 浮点/64-bit 原子 CAS 降级、`PtrKind::Selected` 动态纹理选择、`air.write_imageblock_slice_to_texture_2d` / `air.fast_ceil` 等；修正 `FMT6_16_UINT` 2B 对齐、MSAA 编译标志、`ext2_flags`（A2C/A2O/RasterDiscard）与分片诊断日志；全栈对齐上游 `v0.3.15`（`kernel + flashboot.apfs + ramdisk + refs`），`libannibale-hwinfo`/`libannibale-mad`/`annibale-settingsd` 零报错，Tier-1 报错全部清零（仅剩 `huemap` 64Mi 防 OOM 拦截）。
3. **源头治理 + 架构级热路径瘦身（`clean1` + `arch1`）**：
   - `adreno8_gmu.c` 置 `header[2]=0, header[10]=0` 源头关断 GMU 5 ms `F2H_MSG_PROCESS_TRACE (0x049b)` 中断（零分发层冗余判断，`0x049b` `571 → 0`）。
   - 编译器锁死 Gen8 A830v2，删 Gen7 分支、`ir3_safe`/`ir3_gfx_safe` 冗余实例（每 worker 实例 `4 → 2`）、每 FP16 shader 冗余 NIR 克隆 + `relgpr` 扫描、`spill_retry_nir` 死分支、Mesa 不存在的 weak 空桩与非 FS `min_lod` 猜测；删 `nm_pm4_a740_*` 20 个零调用别名；Render/Compute 描述符打包失败改为 Fail-Fast；Sole-A830 内核无条件发布 `A830DirectMetal`。
   - `a830ImportUserptrBo` 放开任意指针页内偏移零拷贝映射，彻底删除整套 `_callerBytes` CPU 双拷贝镜像层与 20 处热路径 `noteMirroredRead/Write`（零 `FAIL-FAST`）；`_dirtyRtIovas` 改零堆分配内联数组 `uint64_t[16]`；删除 `pm4_a830_cabi.cpp` 死代码与每 512 pass 的热路径 `fprintf`。
4. **根治空载降频/RSCC 休眠跨线程竞态（Run 1 500ms 卡死闭环）**：Sole-A830 下禁用 `annibale_cpufreq` 异步 `AnnibaleGPUIdleSpeed` 线程，由 `a830_feeder_thread` 单线程独占空载降频/bus rest/RSCC sleep，并在首笔提交前无条件 `annibale_gpu_speed_tick_now()` 恢复带宽与频率（活跃路径零锁）。
5. **架构级清理 Batch 2（`2a + 2b`）与原生 USB 补齐**：
   - 本地 Linux XNU 补齐 `__DATA_CONST` `SG_READ_ONLY (0x10)` 并通过 `usb_inject.py`（`mod_init=22, personalities=6, residual_stock_vas=0`）与真机 D0 冒烟验证；生产 96 MiB 镜像已刷入持久 `boot_b` 自主冷启零错通过。
   - **Batch 2a**：生产 iOS 构建消除 `pm4_a830_cabi.cpp` 全部 17 处热路径 stats 原子加；Render `memoryBarrierWithScope`/`WithResources` 精准映射到 `barrierScoped`（不再丢参数全刷 `0xFu`）；`ScanoutUbwc5SidecarTable` 引入 seqlock 无锁 `lookupCopyLockFree`，120 Hz DPU 翻页零互斥锁；`05-a830-annibale-fastpath.patch` 净删 **1,233 行** Sole-A830 零消费者的旧 `AnnibaleGPUUserClient::submitFast`/`fClientLock`/`gA830Fastpath` 死代码（保留 `MiniIOSurfaceDrawn` 无锁 `gpuWaitFast`）。
   - **Batch 2b（H3 源头对齐）**：新增 `07-a830-iosurface-align64.patch` 在内核 `MiniIOSurface` 对自有表面（`parent == NULL && wrapped == NULL`）源头将 `bytesPerRow`/`planeBytesPerRow`/`planeOffset` 向上 64B 对齐，K90 实测将单平面 CPU shadow（`shadow-iosurf` / `surf-base`）从 `30+` 次直接压至 **`0`**；Home2 再创新高 **`116.7 fps`（单轮峰值 `119.1 fps`）**、`>9.5ms 12.1%`，10 手势活跃帧 **`112.6 fps`**（综合 `111.7 fps`），8 份 XNU 补丁零 fuzz + 23/23 宿主门禁全绿。

---

## 核心工程教训（Lessons Learned）

1. **源头治理优先于防御性兜底（已写入 `AGENTS.md` 第 7 条）**：遇到 `unhandled HFI header ...049b` 或 `newBufferWithBytesNoCopy` 指针偏移这类问题，直接修源头（关掉未消费的 GMU trace timer、让 `importUserptr` 支持 `pageBase + viewOff`）既彻底消除了中断/拷贝开销，又避免了在热路径层层叠判断。
2. **清理兜底前必须用源码与真机数据双核实硬件边界**：审计出的候选项并非都能一刀切删除——例如 `_shadowIosurface` 在真机 `clean1` 仍有 33 次非 64B 对齐 IOSurface 命中、`hasUbwc5CpuSurface` 保护 CPU `showLayers()` 不误读 UBWC5 压缩块、`has_predication=false` 规避 Mesa `ir3_ra_validate` 通用 abort bug、`_dirtyRtIovas` 是 47-pass SYSMEM Turbo 精确屏障（应改内联数组而非删除）。
3. **刷入持久分区前必须跑真机 10 手势回归，且不能只看 `analyze_k90_ab.py` 的单值**：`analyze_k90_ab.py` 过滤 `dt < 100 ms` 导致 Run 1 在 G06 发生 500ms×7 卡死时仍误报 `109.9 fps`。每次真机验收必须同时核对 `GPU is not done` 计数、`freeze:` 转储、全步长分布与最后 `tl: v` 时间戳——正是这轮拦截把隐蔽的跨线程 `bus_resting`/RSCC 休眠竞态堵在了刷机之前。
4. **单线程所有权消除跨线程电源竞态**：无锁提交线程（`a830_feeder_thread`）与外部异步 `thread_call`（`gpuIdleSpeedRun`）绝不能并发操作 GMU HFI 30 / `adreno8_bus_resting` / `adreno8_unit_sleep()`；收归单线程所有权既消除 AB-BA 硬件死锁，又维持热路径零锁。
5. **上游对齐与宿主运维纪律**：同步上游版本一律执行全栈基座对齐（`kernel + flashboot.apfs + ramdisk + refs`）；K90 bootloader 不支持 `fastboot oem touch`，统一用 `fastboot oem sh "/annibale/bin/anntouch ..."`；本机 `/tmp` 为 7.7 GiB `tmpfs`，避免堆放 GB 级反汇编/着色器转储导致编译器 `ENOSPC`。
