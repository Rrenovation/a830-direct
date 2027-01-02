# A830Direct

面向 **REDMI K90（SM8750 / Adreno 830v2 / iOS 26）** 的极致性能原生 Metal GPU 驱动框架。

## 工程铁律

1. **性能与极低开销至上**：热路径只保留“两段直击硬件”——Metal Encoder 原地直写 Gen8 PM4，经无锁共享内存环直推 GMU HWSCHED，热路径 **0 锁、0 FFI、0 中间 IR、0 Syscall、0 编译**。
2. **零转译、零长尾兼容层**：不引入 Mesa Gallium 运行时、不引入 Vulkan/Turnip/`metal2vulkan`、不维护 OpenGL ES / PVRTC / 软件回退路径。不支持的格式或特性一律 **Fail-Fast**。
3. **冷热路径硬隔离**：AIR → NIR → Mesa `ir3`（纯静态编译器库）与 PSO 预烘焙完全隔离在冷路径；热路径直接命中持久化二进制缓存。
4. **唯硬指标验收**：所有改动以 CPU 单次 draw 录制耗时、`sop - sub` 延迟、显存带宽/UBWC 5.0 命中率、120 Hz P99 帧时和基准吞吐为准。

## 目录规范

```text
a830-direct/
├── abi/                     # 唯一跨界头文件：控制面 RPC + 64B SubmitSlot + RO StatPage
├── kernel/                  # XNU Adreno 830 HWSCHED 极致内核层
│   ├── hw/                  # 固件/PAS/GMU/8步硬复位/LLCC SCID 9&11 底座
│   ├── smmu/                # TTBR1/TTBR0 拆分 + 每进程独立页表 + 2MiB 大页 + LLCC 0xF4 + 延迟 TLBI
│   ├── dispatch/            # 无锁 SPSC SubmitRing + 极速 HFI 投递 + 选择性重放
│   └── scanout/             # UBWC 5.0 Sidecar + SurfaceFence + DPU 直扫 (x=603 切缝校准)
├── compiler/                # 冷路径纯静态编译层（零 Gallium / 零 Vulkan / 零 libLLVM）
│   ├── air2nir/             # AIR Bitcode → NIR
│   ├── mesa-ir3/            # 固定版本 Mesa 纯静态编译器 (libnir.a + libfreedreno_ir3.a + A830 补丁)
│   └── pso-baker/           # A830 PSO PM4 预烘焙 + 沙箱安全持久化缓存 (MetalPackStore)
├── metal/                   # 单一 ObjC++/C++20 Metal Bundle（零 FFI / 零 PAC 蹦床）
│   ├── pm4/                 # 专用 Gen8 pm4_a830 / 描述符打包 / GMEM 分块 / 布局（零 air_to_nir 依赖）
│   ├── bridge/              # 冷路径单向桥接层（a830_air_pm4_bridge.hpp：air_to_nir → pm4）
│   ├── runtime/             # 零 pm4 依赖的纯 C++ 运行时原语（编译池 / PackCache / func_constants / mps_dag）
│   └── bundle/              # A830DirectMetal.bundle 源码、Info.plist 与 arm64e 链接配置
├── tests/                   # 宿主单元测试（ASan/UBSan，零设备依赖）
├── bench/                   # 性能与真机回归探针（CPU 录制 µs / sop-sub / UBWC 5.0 切缝 / 像素回归）
├── tools/                   # 独立工具（a830-gpubench / a830-emit-replay / a830-screenshot）
├── scripts/                 # 构建与门禁脚本（build-metal-linux.sh / run-host-tests.sh）
└── docs/                    # 架构总设计与 SM8750 硬件核实记录
```

## 文档导航

- [架构决策记录 (ADR-0001)](docs/adr-0001-design-rationale.md)
- [架构总设计](docs/architecture.md)
- [SM8750 / Adreno 830v2 硬件核实基线](docs/hardware-facts.md)
- [实施路线图与性能账本](docs/roadmap.md)
- [开发守则](AGENTS.md)
