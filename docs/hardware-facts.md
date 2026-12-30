# SM8750 / Adreno 830v2 硬件与源码核实基线

本文件汇总从 `refs/hackios-xnu-kernel-redmi-k90-annibale` 与 `refs/Snapdragon-Hackintosh` 源码中直接核实的关键硬件事实，作为 `A830Direct` 开发的硬约束。

## 1. GPU 与固件身份

- **SoC / 机型**：Qualcomm SM8750（Snapdragon 8 Elite），REDMI K90（代号 `annibale`）
- **GPU**：Adreno 830v2（`qcom,adreno-gpu-gen8-0-1`，Chip ID `0x44050001`，Revision `0x08000100`）
- **片上显存与缓存**：12 MiB GMEM、6 CCU、UCHE + **CCHE**（A8xx 新增，framebuffer fetch 前必须发 `FD6_INVALIDATE_CCHE`）
- **固件族**：`gen80000`（GMU `0x15a50` B、`gen80000_sqe.fw`、`gen80000_aqe.fw`、PAS 13 认证 `gen80000_zap.mbn`）
- **关键微引擎**：LPAC 微引擎走 SMMU SID 1（`GEN8_CP_SMMU_STREAM_ID_LPAC = 0x101`），必须路由到 GPU 上下文

## 2. LLCC（系统级缓存）与内存一致性

- **LLCC v6（`0x24800000`）已实测可用**（参考 `refs/hackios-xnu-kernel-redmi-k90-annibale/xnu/files/bsd/dev/annibale/annibale_llcc.c`）：
  - `GPU` = **SCID 9**（5,632 KiB，`LLCC_WRITES | LLCC_WRITES_CACHEABLE`）
  - `GPUHTW` = **SCID 11**（512 KiB，GPU 页表 walker）
  - `DISP` = **SCID 16**（7,168 KiB）
- **GBIF SCID 编程**（参考 `adreno8_gpu.c:520-525`）：
  - `GEN8_GBIF_SCACHE_CNTL1`（`0x3c02`）：5 个 6-bit 读槽全填 `9`
  - `GEN8_GBIF_SCACHE_CNTL0`（`0x3c01`）：3 个 6-bit 写槽填 `9` + bit 8 使能
- **SM8750 一致性差异**：设备树仅 `kgsl_smmu` 标 `dma-coherent`，`kgsl-3d0/gfx3d_user` 默认非一致。
- **PTE 属性优化点**：`MAIR0_NORMAL = 0xf404ff44` 中 **index 3 = `0xF4`（Inner-NC, Outer-WB-RWA）** 专为高通外置 LLCC 设计；新驱动将 GPU 私有 WC BO 的 PTE 设为 **MAIR idx 3（`0xF4`）**，做到 0 CPU cache flush 且吃满 5.5 MiB LLCC。

## 3. HWSCHED 上下文、门铃与 `TTBR1/TTBR0` 拆分

- **原生每上下文硬件队列**（参考 `adreno8_context.c:320-390, 616-646`）：
  - HFI `128` 注册上下文：`{ ctx_id, flags, ttbr0_lo, ttbr0_hi, asid, cb_idx }`
  - HFI `134` 绑定每上下文专属 **4 KiB `s->queue`**、**4 KiB `s->timestamps`（`SOP` +0 / `EOP` +8）** 与 `user_record`
  - 提交只需写 `s->queue_view`（`MSG 130`）+ 更新 `+24` write 指针 + 敲 `GMU_HOST2GMU_SET`（RB0 = bit 2，RB1 = bit 3）
- **每进程独立 `TTBR0` 硬约束**：
  1. 必须启用 `SMMU_CB_TTBR1`（`0xFFFFFF80_00000000+`，T1SZ=25）存放全局常驻固件/SQE/AQE/LPAC/时间戳页；
  2. 低地址 `TTBR0` 由各进程独享并绑定唯一 16-bit ASID；
  3. 启用 `SMMU_CB_ACTLR = 0x32b`；
  4. 引入 2 MiB L2 Block 大页提升与有界延迟 TLBI 攒批（参考 `refs/Snapdragon-Hackintosh/tools/stage1-kc/native-gpu/X1EGpuPageTable.h` & `X1EGpuTlbBatch.h`）。

## 4. 完整 8 步硬件复位底座（可直接复用）

参考 `adreno8_gmu.c:745-948` 的 `adreno8_gmu_force_off()` 与 `adreno8_gpu.c:471-476`：
1. 屏蔽 GMU 中断、`GMU_CX_FALNEXT_INTF=1`、`KEEPALIVE=0`
2. 等待全部 `RSCC_TCS` 变 `IDLE`
3. 放行 `GMU_AHB_FENCE`
4. `GMU_CM3_SYSRESET=1` 冻结 GMU
5. 依次拉起并确认 ACK：`GPU_RBBM_GBIF_HALT`（GX）→ `GPU_GBIF_HALT (CLIENT)` → `GPU_GBIF_HALT (ARB)`（CX）
6. 临时投 `gfx.lvl/gmxc.lvl=1` 后置 `GMU_GX_GDSCR |= GDSC_SW_COLLAPSE` 断电 GX，确认 `CFG_GDSCR` 后撤回投票
7. `GMU_RSCC_CONTROL_REQ=1` 令 RSCC 休眠
8. 释放 CX `GPU_GBIF_HALT=0`；重启后 `gpu_register_config()` 清零 `GEN8_GBIF_HALT` 与 `GEN8_RBBM_GBIF_HALT`

## 5. 显示与 UBWC 5.0 约束（SM8750 DPU 12.0 真机实测确认）

- K90 面板：`1206×2622`、120 Hz、单 DSI Command Mode、DPU 双管道在 **x=603** 处左右切分（`VIG0` `0..602`，`VIG1` `tileStart=592, leftSkip=11`，接缝实测 `gradJump=2` 像素完美、`vig0/1_ubwc_err=0`、`dpu_fsr=0`）。
- DPU SMMU（`apps-smmu@15000000`，SID `0x800/0x802`）已在 `MiniFramebufferDisplaySmmu.inc` 打通 39-bit Stage-1 零拷贝映射。
- UBWC 5.0 参数（`adreno8_gpu.c:498-505`）：`min-access-length = 32`、`highest_bank_bit = 16`；120 Hz 单层全屏功耗压缩格式 ~0.075 W vs 线性格式 ~0.155 W。
- **MDSS 顶层 UBWC 解码版本与解包顺序铁律**（真机根治黑块/闪屏）：
  - K90 UEFI 将 `REG_MDSS_UBWC_CTRL_2`（`0x0AE00000 + 0x150`）留在 `0x3`（UBWC 4.3），而 Adreno 830v2 编码 UBWC 5.0（`mode=4`），DPU 12.0 会在 **`vig0/1_ubwc_err=0` 静默无报错**的情况下把压缩块解成纯黑（仅 0x0d fast-clear 白边正常）。启用 UBWC 5.0 扫出时必须一次性写入 `MDSS_UBWC_STATIC=0x103E`、`MDSS_UBWC_CTRL_2=4`、`MDSS_UBWC_PREDICTION_MODE=1`（对齐 Linux `msm_mdss.c` `sm8750_data`），并在 `a830_dpu_quiesce_ubwc5()` 恢复启动初值。
  - `SSPP_SRC_UNPACK_PATTERN`（`+0x34`）必须设为 **`0x03010002`**（WZYX RGBA）以匹配 `TILE6_3 + UBWC` BGRA8 内存序。
- **Swapchain 3 缓冲 padding 与无闪快切**：
  - `backboardd` 第 3 块 swapchain surface（`sid=2`）不走 `PurpleGfxMem/surfaceForDisplay(props)`，默认缺 82 KiB 无法容纳 UBWC 5.0；内核需对所有匹配显示分辨率的顶层 `MiniIOSurface` 补齐至 `12,849,152 B`。
  - 稳态 UBWC5→UBWC5 翻页走 5 次写寄存器的 `fastAddrOnly` 路径，且切勿在扫出中途清零非双缓冲的 `SSPP_UBWC_STATIC_CTRL` / `SSPP_FETCH_CONFIG`（仅在 `a830_dpu_quiesce_ubwc5()` 复位）。
  - CPU `showLayers()` 绝不可线性读取处于 UBWC 5.0 状态的表面，必须保留 `hasUbwc5CpuSurface` 防护直至全图层走硬件平面合成。

## 6. GMU HFI、电源状态机与 Gen8 编译器硬边界（真机实测确认）

- **GMU `F2H_MSG_PROCESS_TRACE`（`id=155 / 0x049b`）源头关闭**：
  - `adreno8_gmu_hwsched_memory()` 发布 16 KiB `gmu trace` ring 时，因主机不消费 trace 且不推进 `read_index`，必须将 `header[2]`（threshold）和 `header[10]`（timeout）置为 **`0`**（KGSL `kgsl_gmu_core.h` 明确 `0 = disable`），否则 GMU 每 5 ms 触发一次无意义 HFI IRQ 与 `unhandled HFI header ...049b` 刷屏。
- **GMU 空闲降频 / `adreno8_bus_resting` / RSCC 休眠单线程所有权铁律**：
  - `SPEED_DOWN_NS=500 ms`（降 160 MHz）→ `SPEED_REST_NS=1000 ms`（发 HFI 30 `"GPU rest"` 将 `adreno8_bus_resting=true`、DDR 投票退回 row 0/CN0）→ 下一拍 `adreno8_unit_sleep()` 休眠 RSCC。
  - Sole-A830 下严禁 `annibale_cpufreq` 的异步 `thread_call`（`AnnibaleGPUIdleSpeed`）与无锁 `a830_feeder_thread` 并发抢锁操作 GMU 电源；必须由 `a830_feeder_thread` **单线程独占**空闲降频/休眠（仅当 `!anyFeederInflight() && !anyFeederWorkPending()`）并在首笔提交前无条件 `annibale_gpu_speed_tick_now()` 恢复带宽与频率，否则提交落到休眠 RSCC / resting bus 上会导致 EOP 永久停滞且无 `HFI fatal`/`SMMU fault`。
- **Adreno 830v2 描述符与 IR3 编译器硬约束**：
  - **对齐约束**：`FMT6_16_UINT` SSBO 描述符要求 **2B 对齐**（非 4B）；UBO 要求 16B 对齐；线性 TPL1 纹理要求 64B stride/offset 对齐——自有 IOSurface 已由 `07-a830-iosurface-align64.patch` 在 `MiniIOSurface` 源头向上对齐 64B（真机单平面 `surf-base` CPU shadow 归零），仅外部 `wrapped` 内存与 Adreno 无原生采样器的 Apple 2-plane RGB2P（`542 '_RB4'`）保留 `_shadowIosurface`；`ScanoutUbwc5SidecarTable` 120 Hz DPU 翻页走单写多读 seqlock `lookupCopyLockFree` 零互斥锁。
  - **硬件能力与保护**：无原生 FP64 ALU（存活即 Fail-Fast）；无原生浮点/64-bit 硬件原子（通过 Mesa `nir_lower_atomics` 降级为 32-bit 硬件 CAS 循环）；`simdgroup_matrix_8x8` / `simdgroup_async_copy_2d` 报告虚拟 32-lane `threadExecutionWidth` 且 `<64 x f16/bf16/f32>` 按 2-elem/lane 计大小；`kIr3PostFinalizeBlockDefLimit = 67108864`（64Mi spill-matrix 复杂度预算，拦截 `H13FastBayerProc::huemap` 等超大规模核防 OOM）；`has_predication = false` 为规避 Mesa `emit_predicated_branch()` 的 `ir3_ra_validate` abort，上游未修前必须保留。
