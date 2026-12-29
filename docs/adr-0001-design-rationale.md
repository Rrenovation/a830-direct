# ADR-0001: A830Direct 架构决策与演进推演

- **状态**：已采纳（2026-12-29）
- **目标平台**：REDMI K90（SM8750 / Adreno 830v2 / iOS 26）

## 1. 背景与核心立场

在对比两个代表性高通苹果系统移植项目后：
- **K90 现行方案**（`hackios-redmi-k90-annibale`）：`AnnibaleMetal` → 自研 AIR→NIR → **完整 Mesa Gallium (`fd6` + `ir3`)** → `annibale-drm` 模拟 Linux `msm` DRM → XNU `AnnibaleGPU` (`gGPULock` 全局锁) → `adreno8`。优势是快速适配 Gen8 A830 与 iOS 26 长尾应用；代价是 Gallium 单线程全局锁（`rwa_lock`）、Linux ioctl 翻译、`gGPULock` 跨进程争抢、热路径堆分配与同步排空调频。
- **Snapdragon-Hackintosh 方案**（X1E80100 / Adreno X1-85 / macOS 27）：`NativeAdrenoMetalV2`（ObjC++ + Rust FFI + C++ `pm4-a740`，仅静态借用 Mesa `ir3` 编译器）→ 定制 `NativeAdrenoABI v2` → 净室 Kext（2 MiB 大页、延迟 TLBI、双环抢占、UBWC 4.0 直扫）。实测 OpenCL 反超同机 Windows 11，Metal 达 20,999。

**核心决策**：**不走增量修补，彻底推倒重做一套纯粹以极致性能与极低开销为唯一目标的 `A830Direct` 驱动栈；坚决不引入任何 Vulkan 转译、Gallium 运行时与长尾兼容层。**

---

## 2. 架构压缩推演：从“四段直通”压到“热路径两段”

最初构想的四段（Metal 前端 → `pm4-a830` → 共享环/KMD → DPU）经过逐刀剥离，压缩到 ARM64 + Adreno 830 + XNU 的物理下限：

1. **合并「Metal 前端 + `pm4-a830`」→ 原地直写 PM4（Zero-Intermediate-Layer）**
   - 放弃 ObjC++ → Rust FFI（带 arm64e PAC 蹦床）→ C++ PM4 发射器的三层拆法；
   - 单一 ObjC++/C++20 编译单元内，`MTLCommandEncoder` 直接持线程私有 GPU Pinned IB 裸指针 `uint32_t *ib2_cur`：
     - `setRenderPipelineState:` 原地插入预烘焙只读 PSO PM4 块（`CP_INDIRECT_BUFFER`）；
     - `drawPrimitives:` / `dispatchThreadgroups:` 原地直写 Gen8 PM4 到 `IB2`；
     - `endEncoding` 仅在头部拼装极短的 `IB1`（12 MiB GMEM / 6 CCU 分块与 UBWC 5.0 Resolve）。
   - 用 **Epoch 批量延迟回收池** 消灭热路径逐对象 ObjC ARC 原子引用计数。
2. **踢出「XNU 内核提交」→ 无锁 SPSC 共享环 + 硬件直写时间戳（Zero-Syscall）**
   - 废除 Linux `msm` DRM ioctl、`IONew` 堆分配、`copyin` 和全局 `gGPULock`；
   - 用户态往 64B 单缓存行对齐的 `A830SubmitRing` 写入槽位 + `dmb ishst`；
   - 直接只读映射 A830 HWSCHED 硬件的 `s->timestamps`（`SOP +0 / EOP +8`）与 `A830StatPage`：活跃 250 µs 窗口内 **0 syscall 提交、0 syscall 查完成度**。
   - 内核单点消费所有上下文环，**每轮排空合并为 1 次 `GMU_HOST2GMU_SET` MMIO 写**；把 DCVS 调频彻底移出提交热路径，严禁为调频排空 GPU。
3. **剔除运行时编译 → 冷路径纯静态 Mesa `ir3` + 预烘焙沙箱安全缓存**
   - 仅静态链接 `libnir.a` + `libfreedreno_ir3.a` + `libir3encode.a`（零 Gallium / 零 Vulkan / 零 libLLVM）；
   - 预烘焙 PSO 寄存器包 + ISA 机器码持久化到兼容苹果 Seatbelt 沙箱的 `MetalPackStore`（多进程 `flock` flat-pack，规避跨进程裸 `mmap` 沙箱限制）。
4. **显示直通 → GPU UBWC 5.0 直渲进 DPU 扫描页**
   - 复用 K90 已打通的 DPU SMMU，接 `SurfaceFence` + UBWC 5.0 Sidecar 表，120 Hz 单层全屏功耗由线性 ~0.155 W 降至压缩 ~0.075 W。

---

## 3. 读源码证伪与修正清单（关键转折点）

| 初始理论假设 | 源码核实后的真实硬件事实 | 最终采用设计 |
| --- | --- | --- |
| A830 命令提交要挤全局 HFI 队列 0 | HWSCHED 通过 HFI 128/134 给每个上下文分配**独立 4 KiB `s->queue`** 与 **独立硬件 `s->timestamps`（SOP/EOP）** | 直接只读映射 `s->timestamps` 实现 0-syscall EOP 读取；单点合并门铃直写每上下文 `s->queue` |
| 可直接照搬 X1E 开启 `gpu_coherent=1` | SM8750 设备树仅 `kgsl_smmu` 标 `dma-coherent`，`kgsl-3d0/gfx3d_user` 默认非一致；但 **LLCC GPU SCID 9（5.5 MiB）与 GPUHTW SCID 11 均已激活**，只是旧驱动 PTE 用了 `MAIR idx0 (0x44)` 没吃到 LLCC | GPU 私有 BO 全程 **WC 映射 + `MAIR idx3 (0xF4, Outer-WBRWA)`**：0 CPU cache flush 且吃满 5.5 MiB LLCC |
| 每进程独立页表需要占用 SMMU CB4..20 | HFI 128 原生接收每上下文 `TTBR0` 物理根与 16-bit ASID；只需打开 `SMMU_CB_TTBR1`（`TCR = 0xB5193519`）把全局固件/时间戳迁往高地址 | **Split `TTBR1/TTBR0` + CB0 硬件切表** + 2 MiB L2 大页 + 按 ASID 延迟 TLBI 攒批 |
| 需重踩 A830 挂起 GX 复位坑 | K90 最新 `adreno8_gmu.c` 已补齐完整 **8 步 `adreno8_gmu_force_off()`**（`RBBM_GBIF_HALT` → `GBIF_HALT` → `GX_GDSCR` 断电 → `RSCC` 休眠） | 直接继承该 8 步复位与选择性重放底座，不重复造轮子 |
| 跨进程裸 `mmap` PSO 缓存最省事 | 苹果 Seatbelt 沙箱严格限制 App 跨进程 `mmap` | 借鉴 `X1EMetalPackCache.hpp` 采用沙箱安全 flat-pack 缓存模型 |

---

## 4. 不可逾越的物理硬边界

1. **GMU HFI 门铃共享性**：A830 没有每进程独立 MMIO Doorbell，必须保留内核单点投递者写 `GMU_HOST2GMU_SET`；用户态无锁共享环 + 活跃窗口 0 syscall 已达跨进程安全极限。
2. **TBDR 两级 IB 下限**：12 MiB GMEM 分块需在 RenderPass 结束时定型，实时原地写 `IB2` + `endEncoding` 拼 `IB1` 已是 1 趟 CPU 录制的理论极限。
3. **ISA 翻译下限**：iOS App 分发 AIR Bitcode，首次遇到未知 Shader 必须走 `AIR → NIR → ir3`，极限是彻底移出热路径并 100% 命中持久化缓存。

---

## 5. 坚决不做的清单（Fail-Fast 红线）

- ❌ Mesa Gallium / OSMesa / Vulkan Turnip / `metal2vulkan`
- ❌ Linux `msm` DRM ioctl 模拟
- ❌ OpenGL ES（GLD/GLVM）、PVRTC 软件解码、非标线性格式 CPU 拷贝兜底
- ❌ 热路径全局锁、热路径 `IONew`/`malloc`、同步排空 GPU 调频、定时多寄存器健康轮询
