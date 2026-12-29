# `patches/xnu26-k90/` — REDMI K90 XNU 26 分层 Debug 集成补丁包

本目录包含 4 个由 `boot-arg` 门控（默认全 `0`，零风险开机）的 K90 XNU Debug 补丁、薄 IOKit 服务胶水 `A830DirectService.cpp` 以及幂等注入脚本 `scripts/apply-k90-xnu-debug-patch.sh`。

## 1. 一键干跑检查 / 注入 / 回退

```bash
# 1. 在可写 K90 XNU 工作副本上干跑验证（零改动）
./scripts/apply-k90-xnu-debug-patch.sh --check /path/to/hackios-xnu-kernel-redmi-k90-annibale

# 2. 注入头文件 + A830DirectService.cpp + 4 个补丁（幂等）
./scripts/apply-k90-xnu-debug-patch.sh /path/to/hackios-xnu-kernel-redmi-k90-annibale

# 3. 如需一键恢复干净树
./scripts/apply-k90-xnu-debug-patch.sh --revert /path/to/hackios-xnu-kernel-redmi-k90-annibale
```

## 2. 分阶段 `xl run` Boot-Arg 验证矩阵

所有开关默认关闭；通过 `XL_CMDLINE` 逐级点亮，无需永久刷机：

| 阶段 | `XL_CMDLINE` 追加参数 | 补丁文件 | 预期串口日志 / 验收点 |
| --- | --- | --- | --- |
| **Debug 1** | `a830_llcc=1` | `01-a830-llcc-mair3.patch` | `adreno8: a830_llcc=1 active: GPU WC BOs use MAIR idx3 (0xF4...)`；5.5 MiB LLCC SCID 9 生效 |
| **Debug 2** | `a830_llcc=1 a830_direct=1` | `02-a830-direct-service.patch` | `a830: A830DirectService started`；旧 `AnnibaleGPU` 仍正常工作，用户态探针可并发直连 `A830DirectService` |
| **Debug 3** | `... a830_split_ttbr=1` | `03-a830-split-ttbr.patch` | CB0 `TCR == 0xB5193519`、`TTBR1 == root_pa`、`FSR == 0` 且回读校验全通过 |
| **Debug 4** | `... a830_ubwc5=1` | `04-a830-dpu-ubwc5.patch` | 绑定 UBWC 5.0 Surface 后 `fbd_flip()` 自动走 `Sm8750DpuUbwc5Hw` 双 VIG (`x=603`) 翻转；未绑定表面无缝回退线性直出 |
