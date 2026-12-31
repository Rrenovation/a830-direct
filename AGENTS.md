# A830Direct Agent 开发守则

本仓库开发 **REDMI K90（SM8750 / Adreno 830v2 / iOS 26）** 极致性能原生 Metal GPU 驱动。任何接手本仓库的会话必须先阅读：
- [docs/adr-0001-design-rationale.md](docs/adr-0001-design-rationale.md)
- [docs/hardware-facts.md](docs/hardware-facts.md)
- [docs/roadmap.md](docs/roadmap.md)

## 不可违背的红线

1. **零长尾兼容层**：禁止引入 Mesa Gallium 运行时、Vulkan/Turnip/`metal2vulkan`、Linux `msm` DRM ioctl 模拟、OpenGL ES/GLD、PVRTC 或软件回退分支。不支持的特性一律 **Fail-Fast**。
2. **热路径零污染**：禁止在提交/录制热路径引入全局大锁、堆分配（`malloc`/`IONew`）、跨语言 FFI 蹦床、同步排空调频或定时多寄存器 MMIO 轮询。
3. **只服务 Adreno 830v2（Gen8）**：硬件常量、12 MiB GMEM / 6 CCU、CCHE 失效、退化三角形规避、LLCC SCID 9 (`MAIR idx3 0xF4`) 与 UBWC 5.0 全部编译期定死，不背 A6xx/A7xx 历史条件分支。
4. **宿主优先、先测后合**：所有内核数据结构、页表、调度器与 PM4 编码器必须保持**零 IOKit 依赖**以便在 Linux 宿主编译；每次改动后必须执行 `./scripts/run-host-tests.sh` 且在 `-Wall -Wextra -Werror -fsanitize=address,undefined` 下零警告全通过。
5. **只读参考隔离**：`/root/K90/refs/` 仅作只读硬件规格与代码对照，严禁直接修改参考仓；`/root/K90/work/` 属于独立刷机/Root 会话，禁止触碰。
6. **复用成熟典范、手工实现组件必须先询问**：在准备从零手工实现任何新组件、解析器、编译器 lowering pass 或运行时中间层之前，**必须先检查**上游及本地成熟参考项目（如 `/root/K90/refs/Snapdragon-Hackintosh`、`/root/K90/refs/hackios-xnu-kernel-redmi-k90-annibale`、Mesa `freedreno`/`ir3`/`turnip` 或系统框架）是否已有验证过的现成实现并优先复用；**任何需要手工新造组件的情况，必须先向用户说明并征得确认后才能动工**。
7. **源头治理、禁止过度兜底**：发现异常消息、竞态或布局不匹配时，优先从**产生源头**一次性根治（例如关掉无人消费的 GMU trace timer、单线程收口电源状态机、放开 `importUserptr` 消除双拷贝镜像），严禁在热路径或协议分发链上叠加额外判断、静默空桩或冗余回退层；同时在清理既有兜底前，必须先核对源码与真机日志，避免误删真实硬件边界保护（如 64B 线性对齐、CPU 防误读 UBWC 压缩块、Mesa RA bug 规避、64Mi spill-matrix 防 OOM）。

## 常驻协作助手分工（强制委托，解放主会话上下文）

主开发会话负责**统筹规划、架构边界、任务拆解与最终合入验证**；以下两类常驻会话通过 Kettu `send_message` / `get_session` 协同运作：

### 1. 架构规划、编码协作与独立审查小组（核心开发闭环）

| 角色 / 会话名称 | Session ID | 负责范围与规则 |
|---|---|---|
| **主会话（统筹规划）** | 当前会话 | 总体架构设计、模块/目录边界规划、任务切片分派、裁决审查意见与最终构建门禁验证 |
| **代码辅助A** | `d0b8d4cb-c5c5-42d0-b2c2-fe1ba21dea72` | 承接主会话分派的目录/结构规划与独立模块编码任务（与代码辅助B严格隔离不重叠切片） |
| **代码辅助B** | `f7af8588-f54e-413e-ba49-785c70c73eae` | 承接主会话分派的目录/结构规划与独立模块编码任务（与代码辅助A并行协作） |
| **审查专家** | `c406c29d-b8be-4f09-8ae5-9d8425d57614` | **专门负责独立审查「代码辅助A」与「代码辅助B」产出的规划方案与代码改动**，未通过审查不直接合入 |

- **目录规范化参考原则**：规范化本仓库目录与拆分超大单文件（如 `metal/bundle/A830DirectMetal.mm`）时，**参考**（非照搬）`snwct/NativeMetal_SM8750/objc/NativeAdrenoMetalV2/` 的按职责模块化组织风格，同时严格坚守上述全部红线（零 Rust、零 `@try`、`CTR_COUNT=0`、Gen8-only、内核头文件零 STL）。

### 2. 运维、检索与测试常驻助手

| 助手名称 | Session ID | 负责范围 |
|---|---|---|
| **日志分析协助助手** | `0606b123-9f66-4194-92fd-b5817ff284b7` | 真机串口/`fastboot oem log` 原始日志解析、差异对比、统计提取与故障时间线梳理 |
| **快速定位上下文** | `ece0c6e5-6d2d-4b95-a093-dd4bc6c01fc6` | 跨仓库代码检索、参考项目（`Snapdragon-Hackintosh` / `k90-xnu` / Mesa / Linux）对照与精确文件/行号定位 |
| **测试辅助助手** | `5a71c1fc-657d-4e10-bd40-b8d84fc5678a` | K90 真机冷重启、RAM 引导、手势压测/120Hz `touch_lat=1` 基准测试、产物打包验证与宿主测试执行 |
