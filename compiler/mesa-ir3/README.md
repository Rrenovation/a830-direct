# `compiler/mesa-ir3/` — 纯静态 Mesa `ir3` 后端提取规范

本目录仅封装 **Adreno 830v2 (`0x44050001`) 静态着色器编译器边界**，彻底剥离：
- ❌ Mesa Gallium (`fd6` / `pipe_context`)
- ❌ Mesa Vulkan (`Turnip`)
- ❌ `libLLVM`

## 1. 静态库构建与提取目标（macOS / arm64e 交叉构建）

在 Mesa 源码树中关闭一切运行时与 LLVM，仅编译静态编译器库：

```bash
meson setup build-ir3-arm64e \
  --buildtype=release \
  --default-library=static \
  -Dplatforms= \
  -Dglx=disabled \
  -Degl=disabled \
  -Dgles1=disabled \
  -Dgles2=disabled \
  -Dopengl=false \
  -Dgallium-drivers= \
  -Dvulkan-drivers= \
  -Dllvm=disabled \
  -Dshared-llvm=disabled \
  -Dtools=freedreno

ninja -C build-ir3-arm64e \
  src/util/libmesa_util.a \
  src/compiler/nir/libnir.a \
  src/freedreno/ir3/libfreedreno_ir3.a
```

## 2. 硬性验收门槛

1. **零多余动态依赖**：对最终 Metal Bundle 执行 `otool -L`，不得出现 `libLLVM`、`libgallium`、`libvulkan` 或任何 `Turnip`/`Mesa` 动态库。
2. **A830 勘误门禁**：`A830Ir3Driver::compileAndBake()` 在后端输出阶段强制校验：
   - `chip_id == 0x44050001`
   - 64 字节对齐 ISA
   - 三角形管线必须设置 `dgen_rast_mode == kDgenRastLines`
   - `spill_bytes <= cfg.max_spill_bytes`
3. **热路径零编译**：所有编译结果直接写入 `compiler/pso-baker/a830_pso_pack_cache.hpp` 的 Seatbelt `functions0.{data,list}`，重启后 L2 缓存命中率 100%、编译次数为 0。
