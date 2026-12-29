# A830Direct 实施路线图与性能账本

状态图例：`✅ 宿主通过` · `🔧 开发中` · `⏳ 待开始 / 待真机`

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
| XNU SM8750 硬件桥接底座（Split-TTBR + LLCC SCID 9 + 8 步复位 + DPU 双管翻转） | `kernel/hw/a830_hw_bridge.hpp` | ✅ 宿主通过 | `test_hw_bridge` (完整 MMIO 序列与 `A830Dispatcher` 恢复重放闭环；待真机接 `ml_io_map` 实测 `sop - sub < 50 µs`) |
| XNU 8 方法控制面服务 & `ml_io_map`/`IOUserClient` 薄胶水 | `kernel/xnu/a830_xnu_service.hpp`, `kernel/xnu/a830_xnu_io_adapter.hpp` | ✅ 宿主通过 | `test_xnu_service` (全部 8 个冷路径方法 + 2 MiB SMMU + 零 syscall 提交 + K90 UBWC 5.0 翻转全栈闭环) |
| `sop - sub` 延迟探针 & 真机集成清单 | `bench/sop_latency_probe.{hpp,cpp}`, `docs/k90-bringup-checklist.md` | ✅ 宿主通过 / ⏳ 待真机 | `sop_latency_probe` (19.2 MHz 环回 P99 < 50 µs、99.9% 零 syscall；待真机实采回填) |
| K90 XNU 4 阶段 `boot-arg` Debug 补丁包与幂等注入脚本 | `patches/xnu26-k90/`, `scripts/apply-k90-xnu-debug-patch.sh` | ✅ 宿主通过 | `run-host-tests.sh` [15–16/16]（XNU `-std=gnu++17 -fno-exceptions -fno-rtti` + 0-fuzz 注入/幂等/回退闭环） |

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
| SM8750 UBWC 5.0 几何校验、Sidecar 表与 K90 `x=603` 双管切缝规划 | `kernel/scanout/a830_scanout_ubwc5.hpp` | ✅ 宿主通过 | `test_m3_scanout_ubwc5` (VIG0/VIG1 同基址规则、`x=603`→`tileStart=592, skip=11`、`l10r` DX 位、64 槽 LRU) |
| K90 `1206×2622` 单 DSI `x=603` 切缝测试图生成器与软件仿真验证 | `bench/ubwc5_seam_probe.{hpp,cpp}` | ✅ 宿主通过 / ⏳ 待真机 | `test_m3_ubwc5_seam_probe` + `ubwc5_seam_probe` CLI（`602|603` 品红/青色中线 + 1px 偏移拦截；待真机实拍与功耗对照） |

### M4：整机合成接管与极限调优
> **目标**：120 Hz 桌面 P99 `< 8.33 ms`（0% 跨拍），单任务挂起秒级无感恢复。

| 任务 | 状态 | 验收门槛 |
| --- | :---: | --- |
| 接管 `backboardd` / `SpringBoard` | ⏳ 待真机 | 120 Hz 滑动 & 控制中心 P99 `< 8.33 ms` |
| `nm_gpubench` 同机 A/B 对照 | ⏳ 待真机 | 全面压过 K90 原 Gallium 栈 |
| `device const` → `isam` 重排 & 稀疏 spill | ⏳ 待真机 | 大型着色器编译内存/耗时 & 缓冲读吞吐实测提升 |
| （可选）Hexagon CDSP/NPU 异构计算旁路 | ⏳ 远期 | FP16 矩阵计算负载零风险卸载 |

---

## 真机性能对照账本（待真机回填）

| 指标 | K90 旧 Gallium 栈基线 | `A830Direct` 目标 | `A830Direct` 实测 |
| --- | ---: | ---: | ---: |
| 提交到 GPU 开跑延迟 (`sop - sub`) | ~700 µs | **< 50 µs** | _待测_ |
| CPU 单次 draw / dispatch 录制耗时 | _待采_ | **< 1.5 µs** | _待测_ |
| 活跃期每帧提交 syscall 次数 | >= 1 / submit | **0 (轮询窗内)** | _待测_ |
| 120 Hz 全屏单层显示功耗 | ~0.155 W (线性) | **~0.075 W (UBWC 5.0)** | _待测_ |
| 120 Hz 桌面滑屏 P99 帧时 | ~16.67 ms | **< 8.33 ms** | _待测_ |
| `nm_gpubench` 综合吞吐 | _待采_ | **全面领先** | _待测_ |
