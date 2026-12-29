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

## 5. 显示与 UBWC 5.0 约束

- K90 面板：`1206×2622`、120 Hz、单 DSI Command Mode、DPU 双管道在 **x=603** 处左右切分。
- DPU SMMU（`apps-smmu@15000000`，SID `0x800/0x802`）已在 `MiniFramebufferDisplaySmmu.inc` 打通 39-bit Stage-1 零拷贝映射。
- UBWC 5.0 参数（`adreno8_gpu.c:498-505`）：`min-access-length = 32`、`highest_bank_bit = 16`；120 Hz 单层全屏功耗压缩格式 ~0.075 W vs 线性格式 ~0.155 W。
- 待验证项：第二个显示管道从 `x=603`（非 16px 对齐）读取 UBWC 5.0 时的接缝像素校准。
