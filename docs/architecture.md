# A830Direct 架构总设计

## 1. 设计目标

针对 **REDMI K90（SM8750 / Adreno 830v2）**，彻底摒弃 Mesa Gallium、Vulkan 转译、Linux MSM DRM 模拟与长尾兼容层，建立**热路径仅两段直击硬件**的极简原生 Metal 驱动框架。

## 2. 数据流与分层

```text
[冷路径：零运行时阻塞]
  AIR Bitcode ─► air2nir (零 libLLVM) ─► Mesa 静态 ir3 (.a) ─► PSO 预烘焙 ─► 沙箱持久化 PackCache

[热路径 ①：单一 ObjC++/C++20 Metal Bundle（零锁 · 零 FFI）]
  MTLCommandEncoder (TLS 裸指针)
    ├── setRenderPipelineState ─► 插预烘焙 PM4 IB 指针 (CP_INDIRECT_BUFFER)
    ├── setBuffer              ─► 直写固定槽位 64-bit IOVA (Epoch 延迟回收，零热路径 ARC)
    ├── draw / dispatch        ─► 原地直写 Gen8 PM4 到 IB2
    └── endEncoding            ─► 头部拼装 IB1 (12MiB GMEM / 6 CCU 分块 + CCHE 失效 + UBWC 5.0 Resolve)

[零 Syscall 边界：共享内存（WC + LLCC MAIR idx3 0xF4）]
  ├── SPSC SubmitRing (64B 对齐，用户态写 IB1 指针 + dmb ishst)
  └── RO Hardware Timestamps 页 (直接只读映射 A830 HWSCHED s->timestamps，0 syscall 读 EOP)

[热路径 ②：XNU Adreno 830 HWSCHED 极致内核]
  ├── 每进程独立 TTBR0 页表 (39-bit + 2MiB L2 大页 + 延迟 TLBI 攒批)
  ├── 全局共享 TTBR1 (0xFFFFFF80_00000000+，常驻 SQE/AQE/LPAC/Timestamps)
  ├── 无锁 HFI 投递引擎 (直写每上下文 4KiB s->queue + 敲 GMU Doorbell，异步 DCVS 不排空 GPU)
  └── 8 步 GX/GBIF/RSCC 完整硬复位 + 选择性重放

[显示直通]
  A830 UBWC 5.0 渲染目标 ─► SurfaceFence + Sidecar 绑定 ─► 高通 DPU 零拷贝压缩直扫 (x=603 校准)
```

## 3. 明确的 Fail-Fast 边界（坚决不做）

- 不实现 Mesa Gallium / OSMesa / Vulkan Turnip / `metal2vulkan`。
- 不实现 Linux `msm` DRM ioctl 模拟。
- 不实现 OpenGL ES（GLD/GLVM）、PVRTC、非标线性格式软件回退或 CPU 逐行像素拷贝。
- 不在热路径调用全局大锁、堆分配（`IONew`）、同步排空调频或定时 20 寄存器健康轮询。

## 4. 阶段验收门禁

| 里程碑 | 交付内容 | 硬验收门槛 |
| --- | --- | --- |
| **M1** | `abi/` + `kernel/smmu/` + `kernel/dispatch/` | `sop - sub` 延迟 `< 50 µs`；热路径 `0 syscall`；独立 `TTBR0` + 2 MiB 大页 + LLCC `0xF4` 无 SMMU fault |
| **M2** | `compiler/` + `metal/pm4/` + `metal/runtime/` | 单次 draw/dispatch CPU 录制 `< 1.5 µs`；PSO 缓存命中 `0` 编译耗时；`nm_gpubench` 吞吐全面领先旧栈 |
| **M3** | `kernel/scanout/` UBWC 5.0 直扫 | K90 `1206×2622` 120 Hz 在 `x=603` 切缝零裂纹；全屏单层显示功耗降至 `~0.08 W` 级 |
| **M4** | 全系统合成器接管 | 120 Hz 桌面合成 P99 `< 8.33 ms`；10 s 单任务挂起可完整 GX 复位并秒级恢复 |
