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
