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
| K90 XNU 4 阶段 `boot-arg` Debug 补丁包与幂等注入脚本 | `patches/xnu26-k90/`, `scripts/apply-k90-xnu-debug-patch.sh` | ✅ 真机实测通过 (Stage 1~4 全通) | Stage 1 (`a830_llcc=1`) + Stage 2 (`a830_direct=1`) + Stage 3 (`a830_split_ttbr=1` CB0 `TCR=0xB5193519`, `TTBR1!=0`, `FSR=0`) + Stage 4 (`a830_ubwc5=1` DPU 12.0 双管 `x=603` 零错锁存) 全部在 K90 原生零 hack 内核跑通；`00-fix-mc-ce-neon-clobbers.patch` 真机原生通过 ARMv8/v9 CE SHA-512 自检 |

### M2：专用 Gen8 PM4 发射器 + 原地无锁 Metal 前端 + 纯静态 `ir3` 编译层
> **目标**：彻底脱离 Gallium/Vulkan，单次 draw/dispatch CPU 录制 `< 1.5 µs`。

| 模块 | 路径 | 状态 | 验证方式 |
| --- | --- | :---: | --- |
| Gen8 专用 PM4 编码 / 12MiB GMEM 分块 / CCHE / UBWC 5.0 | `metal/pm4/pm4_a830.hpp` | ✅ 宿主通过 | `test_m2_pm4_and_epoch` (奇偶校验、CCHE 屏障、K90 1×2 分块、UBWC 5.0、PSO 勘误) |
| Epoch 批量延迟回收池（零热路径 ARC） | `metal/runtime/epoch_pool.hpp` | ✅ 宿主通过 | `test_epoch_reclaim_pool` (ASan/UBSan 回绕与批量回收) |
| Inline Render / Compute Encoder & Zero-Syscall Queue | `metal/runtime/inline_encoder.hpp` | ✅ 宿主通过 | `test_m2_inline_encoder` (K90 1×2 GMEM、CCHE 自动屏障、端到端 SPSC→HWSCHED 闭环) & `bench/draw_overhead_bench` |
| 纯静态 Mesa `ir3` 后端接口与裁剪规范（零 Gallium/Vulkan/LLVM） | `compiler/mesa-ir3/a830_ir3_backend.{h,hpp}` | ✅ 宿主通过 | `test_m2_ir3_backend` (C11 ABI + A830 勘误/spill 门禁 + `isam` 遥测；arm64e 静态库构建见 `README.md`) |
| 沙箱安全 PSO 预烘焙缓存（零 `mmap` + `flock` + SHA-256） | `compiler/pso-baker/a830_pso_pack_cache.hpp` | ✅ 宿主通过 | `test_m2_pso_baker` (跨进程 `functions0.{data,list}`、截断崩溃恢复、篡改拦截、热启动 0 编译) |
| 零 `libLLVM` AIR→NIR 前端骨架（`.metallib` + LLVM Bitstream VBR6 + `isam`/勘误桥接） | `compiler/air2nir/a830_air_frontend.hpp` | ✅ 宿主通过 | `test_m2_air_frontend` (`MTLB` 解析 + `BC\xC0\xDE` 扫描 + `PsoBakerSession` 0 编译热启动) |

### M3：UBWC 5.0 压缩显存直出 DPU 扫描
> **目标**：显存带宽减半，120 Hz 单层显示功耗由 ~0.155 W 降至 ~0.08 W 级。

| 模块 | 路径 | 状态 | 验证方式 |
| --- | --- | :---: | --- |
| SM8750 UBWC 5.0 几何校验、Sidecar 表与 K90 `x=603` 双管切缝规划 | `kernel/scanout/a830_scanout_ubwc5.hpp` | ✅ 真机实测通过 | `test_m3_scanout_ubwc5` + K90 真机 DPU 12.0 实测（`SSPP_UBWC_STATIC_CTRL +0x044 = 0xC0000000`, `SSPP_FETCH_CONFIG +0x048 = 0x000C0087`, `VIG0/VIG1` 共基址 `src0/src2`, `vig0_ubwc_err=0`, `vig1_ubwc_err=0`, `dpu_fsr=0`） |
| K90 `1206×2622` 单 DSI `x=603` 切缝测试图生成器与真机 GPU→DPU 端到端探针 | `bench/ubwc5_seam_probe.{hpp,cpp}`, `bench/ubwc5_dpu_probe_ios.cpp` | ✅ 真机实测通过 | K90 真机实测 `linear` / `clear` / `gpu-solid` / `gpu-seam` 四模式全通：Adreno 830v2 A2D 硬件压缩 `1206×2622` 切缝图写入全部 `49,856` 个 `16×4` UBWC 5.0 tile（`tile37` 跨 `x=603` 编码 `0x37`），DPU 12.0 双管直出锁存零错，退出后平滑回退 SpringBoard 线性直出（待补整机功耗仪 A/B 对照） |

### M4：整机合成接管与极限调优
> **目标**：120 Hz 桌面 P99 `< 8.33 ms`（0% 跨拍），单任务挂起秒级无感恢复。

| 任务 | 状态 | 验收门槛 |
| --- | :---: | --- |
| 接管 `backboardd` / `SpringBoard` | ⏳ 待真机 | 120 Hz 滑动 & 控制中心 P99 `< 8.33 ms` |
| `nm_gpubench` 同机 A/B 对照 | ⏳ 待真机 | 全面压过 K90 原 Gallium 栈 |
| `device const` → `isam` 重排 & 稀疏 spill | ⏳ 待真机 | 大型着色器编译内存/耗时 & 缓冲读吞吐实测提升 |
| （可选）Hexagon CDSP/NPU 异构计算旁路 | ⏳ 远期 | FP16 矩阵计算负载零风险卸载 |

---

## 真机性能对照账本（REDMI K90 · SM8750 · Adreno 830v2 `0x44050001` 实测）

| 指标 | K90 旧 Gallium/IOKit 栈基线 | `A830Direct` 目标 | `A830Direct` 真机实测 |
| --- | ---: | ---: | ---: |
| 提交到 GPU 开跑延迟 (`sop - sub`) | ~700 µs（同次启动实测 `AnnibaleGPU` 内核平均 1,202–4,273 µs） | **< 50 µs (P99)** | **RB0 `CP_NOP` P50 16.29 µs / P99 36.29 µs**；**Split-TTBR `CP_MEM_WRITE` P50 35.17 µs / P99 40.92 µs / max 48.29 µs**（160 MHz 即达标 ✅） |
| 用户态 SPSC → 内核投递 (`feed - sub`) | N/A（受 `gGPULock` 串行阻塞） | **< 5 µs (P50)** | **P50 0.16–0.54 µs / P99 1.08–3.12 µs**（节流 AO/freq 采样后提速 >3× ✅） |
| 活跃期每帧提交 syscall 次数 | >= 1 / submit | **0 (轮询窗内)** | **100.00% 0-syscall**（`a830_poll_us=5000`，2,000 次 `CP_MEM_WRITE` 0 次 doorbell）✅ |
| Split-TTBR0/TTBR1 硬件页表隔离 | 单 TTBR0 (`TCR=0x803519`, `TTBR1=0`) | **CB0 双 TTBR (`0xB5193519`)** | **实机回读 `TCR=0xB5193519`, `TCR2=0x38071`, `TTBR1=0x8d4070000`, `FSR=0`** ✅ |
| UBWC 5.0 GPU 编码 → DPU 12.0 双管直出 (`x=603`) | 线性直出（无硬件压缩） | **双管零错直出 + 平滑回退** | **49,856/49,856 tile 真实 GPU A2D UBWC 5.0 编码，VIG0/VIG1 `taken=1`, `ubwc_err=0/0`, `dpu_fsr=0`, 退出零回退拷贝恢复 SpringBoard** ✅ |
| CPU 单次 draw / dispatch 录制耗时 | _待采_ | **< 1.5 µs** | _待 M2 arm64e dylib 实测（Host `-O3` 9.13 ns/draw）_ |
| 120 Hz 全屏单层显示功耗 | ~0.155 W (线性) | **~0.075 W (UBWC 5.0)** | _DPU UBWC 5.0 零错通路已闭环，待电源计 A/B 读数_ |
| 120 Hz 桌面滑屏 P99 帧时 | ~16.67 ms | **< 8.33 ms** | _待 M4 实测_ |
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
