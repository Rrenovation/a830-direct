# REDMI K90 (SM8750 / Adreno 830v2) 真机 XNU 集成与带起清单

本清单用于 K90 双系统与 Root 环境就绪后，将已在宿主通过 14 项 ASan/UBSan 全栈验证的 `A830Direct` 零阻力接入 K90 XNU 内核并完成真机性能验收。

> 铁律提醒（详见 `AGENTS.md`）：**严禁引入任何 Gallium / Vulkan / MSM DRM ioctl / `gGPULock` / 提交热路径同步 DCVS 排空 / 定期 20 寄存器 MMIO 轮询。**

---

## Phase A：XNU 内核薄胶水对接（文件级映射）

| K90 参考内核文件 (`refs/hackios-xnu-kernel-redmi-k90-annibale/`) | `A830Direct` 对应模块 | 对接动作 |
| --- | --- | --- |
| `xnu/files/bsd/dev/adreno8/adreno8_gpu.c` (`gpu_register_config`) | `kernel/hw/a830_hw_bridge.hpp` (`Sm8750GpuHw`) | 保留 `gen80000` 微码加载与时钟启动；释放 `GBIF_HALT`/`RBBM_GBIF_HALT` 并启用 `LLCC_GPU (SCID 9)` + `GPUHTW (SCID 11)` |
| `xnu/files/bsd/dev/adreno8/adreno8_gmu.c` (`adreno8_gmu_force_off`) | `kernel/hw/a830_hw_bridge.hpp` (`forceOff8Step`) | 直接接入 8 步 GX/GBIF/RSCC 复位与 `A830Dispatcher::recoverAndReplay()` 选择性重放 |
| `xnu/files/bsd/dev/adreno8/adreno8_context.c` (HFI 128/130/134) | `kernel/dispatch/a830_hwsched_queue.hpp` + `kernel/smmu/a830_smmu_regs.hpp` | CB0 切为 Split-TTBR0/TTBR1（`TCR=0xB5193519`, `MAIR0=0xF404FF44`, `ACTLR=0x32B`）；将全局微码/`s->queue`/`s->timestamps` 迁入 `TTBR1`，每进程 `TTBR0 + ASID` 通过 HFI 128 绑定；用户态 RO 映射 `s->timestamps` |
| `xnu/files/bsd/dev/adreno8/adreno8_memory.c` (BO 分配与页表) | `kernel/smmu/a830_pagetable.hpp` + `kernel/smmu/a830_tlb_batch.hpp` | GPU WC BO 默认改用 **`MAIR idx3 (0xF4)`**（命中 5.5 MiB LLCC SCID 9，0 CPU cache flush）；>= 2 MiB 走 L2 Block 大页；释放走 `TlbBatchQueue` 异步攒批 |
| `xnu/files/iokit/Kernel/AnnibaleGPU.cpp` (旧 `gGPULock` + 堆分配提交) | `kernel/xnu/a830_xnu_service.hpp` + `kernel/xnu/a830_xnu_io_adapter.hpp` | 替换为固定 8 方法冷路径 `dispatchExternalMethod()`；热路径由独立内核投递线程无锁消费 64B `A830SubmitRing`，单轮单次合并写 `GMU_HOST2GMU_SET` |
| `xnu/files/iokit/Kernel/MiniFramebufferDirect.inc` & `MiniFramebufferDpuScale.inc` | `kernel/scanout/a830_scanout_ubwc5.hpp` + `kernel/hw/a830_hw_bridge.hpp` (`Sm8750DpuUbwc5Hw`) | 在直出路径开头查 `A830KernelService::flipSurfaceIfUbwc5(sid)`：命中 Sidecar 表即走 UBWC 5.0 双 VIG (`x=603`) 原子翻转，否则按既有线性直出回退 |

---

## Phase B：首次真机 Bring-Up 验收门禁（M1）

1. **Split-TTBR + LLCC 冒烟校验**：
   - 核对内核启动日志：CB0 `TCR == 0xB5193519`、`MAIR0 == 0xF404FF44`、`ACTLR == 0x32B`、`TTBR1 != 0`。
   - 确认 `LLCC_GPU (SCID 9)` 与 `LLCC_GPUHTW (SCID 11)` 均激活，且无 SMMU Context Fault (`FSR == 0`)。
2. **零 Syscall 提交与 `sop - sub` 延迟实测**：
   - 在 K90 真机运行 `sop_latency_probe`（连发 1,000 次空 NOP IB1，记录 19.2 MHz `GMU_ALWAYS_ON` 差值）：
     - **活跃期零 syscall 占比**：`> 99%`（仅冷唤醒触发 1 次 `A830_METHOD_RING_DOORBELL`）。
     - **`sop - sub` P99**：目标 **`< 50 µs`**（旧 Gallium/IOKit 栈基线 `~700 µs`）。
3. **单任务挂死无感恢复演练**：
   - 在 RB1 注入死循环 IB1，同时保持 RB0 合成器持续刷帧：
     - 验证 8 步 `forceOff8Step()` 完成后，仅丢弃罪魁提交，RB0 与无辜 RB1 自动重放；连续 3 次挂死触发该 PID 隔离，RB0 始终豁免。

---

## Phase C：K90 `1206×2622 → 1156×2510` UBWC 5.0 `x=603` 切缝校准（M3）

1. **视觉测试图实拍**：
   - 通过 `bench/ubwc5_seam_probe` 生成 `1206×2622` UBWC 5.0 测试图并经 `A830_METHOD_BIND_SCANOUT_UBWC5` 直出 DPU：
     - 放大检查屏幕垂直正中线（逻辑 `x=602 | 603`、物理面板 `x=577 | 578`）：**品红/青色紧贴无缝、45° 白色斜线无 1 像素错位、无裂纹或色偏**。
     - 若出现错位，优先核查 `VIG1` 是否严格遵守 **同基址铁律**（`SRC0_ADDR`/`SRC2_ADDR` 与 `VIG0` 相同）及 `SW_PIX_EXT left_skip = 11`、`OP_MODE.SPLIT_ORDER = 1`。
2. **120 Hz 功耗实测对照**：
   - 静态 120 Hz 全屏单层扫描：对比线性直出（~0.155 W）与 UBWC 5.0 直出（目标 **~0.075 W**），回填 `docs/roadmap.md` 真机性能账本。

---

## Phase D：M2 静态 `ir3` 合入与 M4 整机合成接管

1. **macOS / arm64e 交叉编译静态 `ir3`**：按 `compiler/mesa-ir3/README.md` 编译 `libmesa_util.a` + `libnir.a` + `libfreedreno_ir3.a`，`otool -L` 确认 **0 Gallium / 0 Vulkan / 0 `libLLVM`** 依赖。
2. **接管 `backboardd` / `SpringBoard`**：验证 120 Hz 桌面滑动与控制中心 P99 `< 8.33 ms`（0% 跨拍），运行 `nm_gpubench` 完成与 K90 旧栈同机 A/B 对照并回填 `docs/roadmap.md`。
