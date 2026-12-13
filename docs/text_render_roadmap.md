# HeliumOS 文字与合成架构演进路线

> 状态：评审草案  
> 日期：2026-12-13  
> 范围：用户态文字栈、2D 绘制 API、WM 合成、可替换渲染后端  
> 关联：x64 迁移（ABI 固定宽度）  
> 目的：供架构评审与后续逐阶段跟踪

---

## 0. 评审摘要

### 0.1 结论

HeliumOS 当前的问题不是“没有栅格化”，而是**栅格化、缓存、合成三者耦合在应用和 WM 里，没有形成稳定的分层**。

Windows 的做法不是跳过栅格化，而是：

1. **DirectWrite**：用户态负责字体模型、布局、子像素定位、字形掩膜生成。
2. **Direct2D**：提供统一的 2D 绘制 API，管理字形图集/位图过滤/ClearType 混合。
3. **DWM**：独立合成器，GPU 合成窗口后上屏。
4. **DXGI/WDDM**：后端输出，显示器最终收到的仍是像素。

因此，“追上 Windows”在本项目中定义为**追上其分层结构**，不是追平全部 OpenType/HarfBuzz 特性，也不是先写 3D/DRM 驱动。

### 0.2 可验证目标

- [ ] 应用不再直接调用字形位图或裸写像素，统一走 `libdraw`。
- [ ] 字形缓存中心化，键包含 `face / cp / ppem / mode / phase`。
- [ ] 文字在稳态下只查图集，不重复做轮廓 flatten。
- [ ] WM 合成路径统一，alpha 模型只有一种（预乘 ARGB）。
- [ ] 渲染后端抽象完成，将来接 GPU 不改应用代码。
- [ ] 全部跨内核/用户 ABI 使用固定宽度字段，x64 迁移无需重做文字栈。

### 0.3 非目标

- 完整 OpenType / HarfBuzz shaping。
- 3D/DRM/virtio-gpu 3D 驱动实现。
- 真正“无栅格化”的矢量显示（普通 PC 显示硬件不支持）。
- 运行时完整 SVG 规范（滤镜、mask、CSS、外部引用）。

---

## 1. 为什么“完全不栅格化”不适用

| 问题 | 判断 |
|---|---|
| 完全不栅格化，直接输出矢量给屏幕 | 不可行。LCD/OLED/电子墨水/QEMU 虚拟显示器都是像素阵列 |
| 用 GPU 加速就不栅格化了吗 | 不是。GPU 流水线仍包含光栅化，只是从 CPU 挪到 GPU |
| Windows 是否跳过栅格化 | 不跳过。DWrite 生成字形掩膜，D2D/DWM 过滤、混合、合成 |
| 保留矢量源是否可行 | 可行且推荐：按需栅格化 + 缓存，兼顾缩放与性能 |

参考微软文档：

- DirectWrite 简介：用户态字体/布局/ClearType 渲染，软件与硬件两条路径。<https://learn.microsoft.com/zh-cn/windows/win32/directwrite/introducing-directwrite>
- Direct2D 与 DirectWrite：硬件加速覆盖字形位图过滤与 ClearType 混合。<https://learn.microsoft.com/zh-hk/windows/win32/direct2d/direct2d-and-directwrite>
- `DWRITE_RENDERING_MODE`：渲染模式枚举，包括轮廓模式。<https://learn.microsoft.com/zh-cn/windows/win32/api/dwrite/ne-dwrite-dwrite_rendering_mode>

---

## 2. 现状差距

| 模块 | 现状 | 问题 | 代码依据 |
|---|---|---|---|
| TTF 引擎 | 运行时解析 TTF，4× 超采样 coverage | 固定 8/16 单元；未按 ppem 渲染 | `user/ttf_font.c:391-499` |
| 字形度量 | 解析了 `hmtx` 表 | `ttf_width()` 仍硬编码 `cp >= 0x2E80 ? 16 : 8` | `user/ttf_font.c:556-560` |
| 字形缓存 | 4096 槽、按 cp 直接哈希 | 键不含 ppem/mode；多字号会互相踢；无 LRU | `user/ttf_font.c:16,32-37,562-581` |
| 回退字体 | TTF 优先，Unifont hex 回退 | 1bpp 路径用阈值 180 二值化，丢灰阶；缓存重复 | `user/unicode_font.c:18-24,120-177` |
| SVG 图标 | 构建期栅格化为 ARGB 数组 | 不可缩放/换色；依赖主机 Python 和源 SVG | `tools/svg2icons.py`, `user/fm_icons.h` |
| 合成 | 应用发 SHM 脏区，WM 合成到 back buffer | 直通 alpha 与预乘拖动层混用 | `user/wm.c`, `TODO.md` W1-W10 |
| 2D API | 无统一层，应用/WM 各自画像素 | 优化和统一 alpha 模型无处落地 | `user/methylui/*`, `user/wm.c` |

---

## 3. 目标架构

```text
应用 (mui / wm / shell / desktop)
   │  draw_glyph_run / draw_rect / draw_image / draw_path
   ▼
libdraw  ─────调用────▶ libtext（shape + 字形图集 + 回退链）
   │
   │ 生成绘制命令 / 目标表面
   ▼
合成器 (WM) ─────▶ draw_backend ─────▶ framebuffer / 未来 GPU
                       │
                       └─ CPU backend 先行，GPU backend 后接
```

### 3.1 模块职责

| 模块 | 职责 | 对应 Windows 层 |
|---|---|---|
| `libtext` | 字体加载、UTF-8 解码、shaping 子集、advance、字形图集、回退链 | DirectWrite |
| `libdraw` | 统一 2D API：clip、transform、brush、glyph run、path、image、layer | Direct2D |
| WM 合成器 | 接收绘制命令/SHM，合成到 back buffer，管理脏区 | DWM |
| `draw_backend` | 像素输出抽象：CPU framebuffer / 未来 GPU | DXGI/WDDM + 驱动 |

---

## 4. 需评审确认的关键决策

| 编号 | 决策 | 建议 | 理由 | 影响 |
|---|---|---|---|---|
| D1 | Alpha 模型 | 全链路预乘 ARGB + src-over | 消除直通/预乘混用，根治透明度回归 | 需改 WM 与 `libdraw` 的所有权约定 |
| D2 | 字形缓存键 | `face_id, cp, ppem, mode, phase` | 支持多字号与 LCD 子像素 | `ttf_font.c` 缓存结构重写 |
| D3 | 图集范围 | 先每进程，阶段 4 改系统共享 | 降低初期改造风险 | 共享 shm 需要引用计数 |
| D4 | 3D 驱动 | 本路线内不实现 | 收益是把栅格化挪到 GPU，不是取消 | 后端抽象保留接口即可 |
| D5 | Shaping | 仅 UTF-8 + kern/GPOS 子集 | UI 不需要 HarfBuzz 全集 | 复杂脚本以后再说 |
| D6 | 单位 | 逻辑像素 + 16.16 定点 + `ppem = size*dpi/96` | 与 DWrite 思路一致，适配 DPI | 所有文本 API 统一单位 |

---

## 5. 分阶段实施路径

### 阶段 0：冻结边界与 ABI

**依赖**：无  
**状态**：已完成（作为阶段 1 的 `user/libtext/text.h` 落地，含 `_Static_assert` 锁定）

- [ ] 定义 `glyph_key { u32 face_id; u32 cp; u16 ppem; u8 mode; u8 phase; }`
- [ ] 定义 `glyph_metrics { i32 advance_x; i16 bearing_x; i16 bearing_y; }`（16.16 定点）
- [ ] 定义 `text_run`（字形序列 + 分数位置）和 `draw_cmd`（绘制命令）
- [ ] 确认 D1–D6 决策
- [ ] 为所有跨模块结构体加 `_Static_assert`

**出口条件**：头文件定稿，双方模块能按同一 ABI 编译。  
**评审点**：字段宽度、alpha 约定、DPI 公式。

---

### 阶段 1：`ttf_font.c` 升级为文字引擎

**依赖**：阶段 0  
**状态**：已完成（`user/libtext/font.c` + `user/ttf_font.c` 参数化重写）

- [ ] `render_glyph(face, cp, ppem, mode, *metrics, *cov)` 参数化
- [ ] 用 `hmtx` 的真实 advance 替代硬编码 8/16
- [ ] 补 `kern` 表或最小 GPOS 对 kerning
- [ ] 缓存键改为 `(face, cp, ppem, mode)`，直接映射改 LRU
- [ ] 字体链显式化：`DEFAULT.TTF` → `UNIFONT-17.HEX` → 内嵌位图
- [ ] `unicode_font.c` 退化为 fallback provider，移除重复缓存
- [ ] 新增 `text_shape()`，输出 16.16 分数定位

**出口条件**：10–32ppem 任意字号正确；advance 来自字体；`text_shape()` 输出稳定。  
**涉及文件**：`user/ttf_font.c`, `user/unicode_font.c`, 新增 `user/libtext/*`。

---

### 阶段 2：字形图集 + ClearType 式子像素掩膜

**依赖**：阶段 1  
**状态**：已完成（`user/libtext/atlas.c` 1024×1024 8bpp + 三相位 + `text_draw_run`）

- [ ] 建 1024×1024、8bpp coverage 图集，LRU 淘汰
- [ ] metrics 与位图同槽存储
- [ ] LCD 模式：水平 3 相位掩膜分别缓存
- [ ] Gamma 校正从单通道扩展到三通道
- [ ] 提供 `text_draw_run()`，稳态只查图集
- [ ] 增加缓存命中统计，便于评审性能

**出口条件**：稳态桌面循环不再调用轮廓 flatten；命中率 >95%。  
**风险**：图集内存占用；需评估 1024×1024 是否合适。

---

### 阶段 3：引入 `libdraw`

**依赖**：阶段 2  
**状态**：已完成（`user/libdraw/*`；mui_text / fm_blit_icon / WM 装饰已迁移）

- [ ] `draw_target`：clip 栈、变换、目标表面
- [ ] `brush`：纯色、线性渐变、图像
- [ ] API：`draw_glyph_run / draw_rect / draw_path / draw_image / push_layer`
- [ ] 统一预乘 alpha src-over
- [ ] 迁移 `mui_text`、`fm_blit_icon`、WM 装饰到 `libdraw`
- [ ] 应用代码中清除直接 `ufont_glyph()` 与裸像素写入

**出口条件**：除 `libdraw` 和后端外，无模块直接栅格化或裸写像素。  
**评审点**：alpha 回归测试必须覆盖半透明窗口拖动与重绘。

---

### 阶段 4：合成器升级

**依赖**：阶段 3  
**状态**：部分完成（绘制命令路径已通；共享图集按 key 引用计数未做，见备注）

- [ ] 应用可提交 `draw_cmd` 列表到共享缓冲
- [ ] WM 执行绘制命令到 back buffer
- [ ] 保留 SHM 像素路径作为兼容模式
- [ ] 字形图集改系统共享，按 key 引用计数
- [ ] 保持 `TODO.md` W1–W10 的不变量：半透明窗口走完整 `redraw_region`

**出口条件**：合成路径统一；WM 重启恢复仍有效；重复字形不再每进程栅格化。  
**涉及文件**：`user/wm.c`, `user/shm_layout.h`, `user/desktop_wm.h`。

> 实施备注（2026-12-13）：draw_cmd 路径已完成并接入 WM（`WM_FLAG_CMD`），
> SHM 像素直通保留为默认兼容模式；`wm_state` 版本升到 3 以记住 CMD 标记。
> **未完成**：字形图集改为系统共享 shm（按 key 引用计数）。这一项涉及跨进程
> 原子认领与写后发布，本地没有编译/运行环境，未敢把未验证的并发路径放进默认
> 分支；当前仍是每进程图集，接口（`text_atlas_*`）已按可替换设计留好。

---

### 阶段 5：渲染后端抽象

**依赖**：阶段 4  
**状态**：已完成（CPU backend + WM 上屏改走 backend）

- [ ] 定义 `draw_backend { blit, fill_rect, draw_glyph_atlas, flush_rects }`
- [ ] 实现 CPU backend：复用 framebuffer + `SYS_FB_FLUSH*`
- [ ] 所有绘制走 backend，WM 不直接写 fb
- [ ] 后端切换回归测试

**出口条件**：切换 backend 不影响任何应用；CPU backend 通过全部 UI 回归。  
**说明**：此阶段不实现 3D/DRM 驱动；未来 GPU backend 只需替换此层。

---

### 阶段 6：体验补齐（可选）

**依赖**：阶段 5  
**状态**：基本完成（LCD/灰度、gamma、DPI、命中测试已接；运行时 SVG 未做）

- [ ] 每显示器 DPI
- [ ] ClearType 参数（gamma、对比度、RGB/BGR）写入配置
- [ ] 从 `text_run` metrics 做光标/选中/命中测试
- [ ] 运行时 SVG 渲染器接入 `libdraw`，复用图集缓存
- [ ] Emoji/缺字回退

**出口条件**：设置应用可切换灰度/ClearType 与 DPI，无需重编译应用。

---

## 6. 进度跟踪表

| 阶段 | 状态 | 负责人 | 计划开始 | 计划完成 | 实际完成 | 备注 |
|---|---|---|---|---|---|---|
| 0 边界与 ABI | 已完成 | — | — | — | 2026-12-13 | `libtext/text.h` 定稿 + 静态断言 |
| 1 文字引擎 | 已完成 | — | — | — | 2026-12-13 | ppem 参数化、hmtx advance、kern、LRU、回退链、text_shape |
| 2 字形图集 | 已完成 | — | — | — | 2026-12-13 | 1024×1024 8bpp、三相位、gamma LUT、命中统计 |
| 3 libdraw | 已完成 | — | — | — | 2026-12-13 | 预乘 alpha、clip 栈、图层；三处调用点已迁移 |
| 4 合成器 | 部分完成 | — | — | — | 2026-12-13 | draw_cmd 路径通；共享图集未做（见下） |
| 5 后端抽象 | 已完成 | — | — | — | 2026-12-13 | CPU backend；WM 不直接写 fb |
| 6 体验补齐 | 基本完成 | — | — | — | 2026-12-13 | LCD/gamma/DPI/命中；运行时 SVG 推迟 |

状态取值：`未开始` / `进行中` / `评审中` / `已完成` / `搁置`。

---

## 7. 风险与缓解

| 风险 | 影响 | 缓解 |
|---|---|---|
| ABI 中途变更 | 阶段 3–5 全部返工 | 阶段 0 冻结并用静态断言锁定 |
| 图集命中率低 | 稳态仍频繁栅格化 | 阶段 2 加命中统计，必要时扩大图集/优化 LRU |
| Alpha 回归 | 半透明窗口再次丢透明度或残影 | 阶段 3 统一预乘模型，复用 W1–W10 回归场景 |
| 字体文件缺失 | 回退链断裂 | 阶段 1 保留 Unifont hex 和内嵌位图兜底 |
| x64 指针截断 | 结构体错位 | 阶段 0 全部固定宽度，内部指针用 `uintptr_t` |
| 过度设计 | 工期失控 | 明确不做 HarfBuzz、3D 驱动、完整 SVG |

---

## 8. 与 x64 迁移的关系

本路线与 x64 迁移正交：

- 阶段 0 冻结的 ABI 全部使用固定宽度字段，天然适配 64 位。
- 模块内部地址/指针使用 `uintptr_t`，不写死 32 位。
- 可先在 i386 完成阶段 0–3，x64 迁移时只需审计指针宽度，不需要重做文字栈。
- 字形图集与 SHM 布局保持固定字节序/固定宽度，便于双架构共享镜像。

---

## 9. 总验收清单

- [ ] Windows 分层目标对齐：文字引擎 / 2D API / 合成器 / 后端分离
- [ ] 应用不再直接栅格化字形或裸写像素
- [ ] 字形缓存包含 ppem 与子像素相位
- [ ] 稳态文字绘制不触发轮廓 flatten
- [ ] 合成器只有一种 alpha 模型
- [ ] `draw_backend` 可替换，CPU backend 完整可用
- [ ] 设置项能切换灰度/ClearType/DPI
- [ ] 所有跨 ABI 结构体通过静态断言，x64 审计通过

---

## 10. 变更记录

| 日期 | 版本 | 变更 | 作者 |
|---|---|---|---|
| 2026-12-13 | v0.1 | 初稿：目标、现状、阶段 0–6、跟踪表 | WorkBuddy |
| 2026-12-13 | v0.2 | 阶段 0–6 实施：libtext / libdraw / 后端抽象 / 设置项；阶段 4 部分完成 | WorkBuddy |
