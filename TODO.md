# HeliumOS TODO List（更新版）

---

## 一、已完成基线

```
✅ .bss 清零（elf_loader 用 addr += 1）
✅ PCB 大小溢出（删 fat32_file.buffer）
✅ sys_kill 释放 self 引用
✅ sys_kill 从 blocked_list 摘链
✅ proc_free_pcb 从所有队列摘链
✅ wake_up_waiters 用 grave_next（不污染 proc_next）
✅ 新架构上下文切换（switch_to 重写 + enter_user_mode）
✅ syscall_regs 机制移除
✅ 用户指针检查统一 check_user_range
✅ 清理注释痕迹（★ ← 等）
✅ fat32 LFN 检查
✅ task_create 部分失败回滚
✅ sys_brk 部分失败回滚
✅ fat32 cluster 环检测
✅ H1 用户指针页映射检查（方案 A）
✅ H2 PMM/VMM 范围对齐（PSE 4MB 大页，0..1GB）
✅ H14 fs/dev release_all 遍历调 close（方向 A）
✅ C1-C4 调试日志与残留清理
✅ F1 argv 传递（crt0 + 栈布局 + spawn 传参）
```

---

## 二、架构演进路线

### 批次 A：dev 扩权 + tty 诞生（消解 console）

**目标**：dev 成为唯一硬件入口；console 分解为 screen dev + tty 子系统。

| 项 | 说明 | 备注 |
|---|---|---|
| A.1 screen 注册为 dev | vga_ops（write 写像素 / ioctl 做 clear/color/cursor） | DEV_TYPE_VGA 已定义 |
| A.2 tty 子系统诞生 | 从 console.c 演化；内部经 `dev_get_ops` 访问 screen / keyboard | font 全局一份 |
| A.3 device.c 加 `dev_get_ops` | 内核态拿 ops 的接口 | ~10 行 |
| A.4 syscall 13~19 改调 tty_* | 段语义重定位 | 顺带处理 H3 |
| A.5 合并 H3 | tty_set_color 参数范围检查 | 随 A.4 一起 |
| A.6 合并 F7 | 串口注册 DEV_TYPE_SERIAL；kprintf 走 dev | 若并入则 A 变"三设备" |
| A.7 删除 console.c | 或改名 tty.c | — |

**完成标志**：`[TTY]` 启动日志；`dev_open(DEV_TYPE_VGA)` 可用；printf/shell 一切正常。

**遗留**：键盘字符分叉（`read(0)` 与 `dev_open(KEYBOARD)` 抢同一缓冲）→ 推到 C.2。

---

### 批次 B：标准流 slot（F11 的具体化）

**目标**：`read(0)` / `write(1)` 从魔数变成进程 slot 分派。

| 项 | 说明 |
|---|---|
| B.1 task 加 stdin/stdout/stderr slot | NULL = 默认 tty |
| B.2 io_slot 结构 | type + data + refcount |
| B.3 sys_read / sys_write 分派 | NULL/TTY → tty；FILE → fs；DEV → dev；NULL → 丢弃 |
| B.4 spawn arg3 编码重定向 | 高 16 位 stdin fd，低 16 位 stdout fd，-1 = 不重定向 |
| B.5 task_exit 释放 slot | — |
| B.6 合并 H9 | 移除 waitpid，统一到 wait(handle, ...) |

**依赖**：批次 A（tty 存在）。

**完成标志**：`cmd > file`、`cmd < file`、`echo hi > /dev/null` 可用。

**遗留**：slot 继承（spawn 时子进程默认 slot 置 NULL）→ 将来再做。

---

### 批次 C：子系统补全

三个独立子任务：

| 项 | 说明 | 复杂度 |
|---|---|---|
| C.1 前台 / 后台 + 键盘归属 | tty 有"当前前台"；键盘输入只发前台；shell 用 tty_set_foreground | 1~2 天 |
| C.2 信号 | proc 加 pending_signal；kill 扩展语义；用户 handler；Ctrl+C | 2~3 天 |
| C.3 IPC（pipe） | 独立子系统；pipe_handle 表；slot 加 SLOT_PIPE；阻塞读 | 3~5 天 |
| C.4 合并 A1 | 孤儿进程 reaper（init 进程模式）| 半天 |
| C.5 合并 H4 | normalize_path 栈使用降到安全范围 | 中 |

**顺序**：C.4（A1 合并）→ C.1 → C.2 → C.3 → C.5。

**完成标志**：Ctrl+C 能终止前台进程；`cmd1 | cmd2` 可用；父进程先退不影响子进程。

---

### 批次 D：图形子系统（远期）

- graphics 子系统（gfx_draw_line / fill_rect / blit / set_pixel）
- 独立 gfx_handles
- tty 与 graphics 共享屏幕（分区或全屏切换）
- 依赖 screen dev 的"写像素矩阵"接口（批次 A 已提供）

---

### 批次 E：网络 / 安全（远期）

- net 子系统（socket API，net_handles，网卡驱动）
- security 子系统（uid/gid/capability）

---

## 三、加固 Backlog（H 剩余）

| 编号 | 问题 | 位置 | 优先级 | 备注 |
|---|---|---|---|---|
| H1.B | Exception table（用户访问识别） | isr_handler + stub | 低 | mmap / demand paging / SMP 前 |
| H5 | vmm_map_user_page 不检查重复映射 | vmm.c | 低 | 当前调用者无重复 |
| H6 | sys_spawn 失败路径与 task_create 一致性 | syscall.c | 低 | 罕见路径 |
| H7 | 双 default_volume | fat32.c / volume.c | 低 | 无实际影响 |
| H8 | user_stack_phys 死字段 | task.h | 低 | 可随任何 task.c 改动清 |
| H10 | wake_up_waiters 里 wait_target==NULL 模糊 | task.c | 低 | 保留 + 注释 |
| H11 | elf_loader 不检查 filesz > memsz | elf_loader.c | 低 | 恶意 ELF |
| H12 | elf_loader vaddr + memsz 溢出 | elf_loader.c | 低 | 恶意 ELF |
| H13 | fs_open 打开目录语义 | fs.c / fat32.c | 低 | 明确返回 EISDIR |
| F8 | 内核堆 > 2048 | heap.c | 中 | 需要时再做 |
| F9 | FAT32 长文件名支持 | fat32.c | 低 | 当前跳过 LFN |
| F10 | FAT32 扇区缓存 | fat32.c | 低 | 性能 |
| F5 | RTC 时间 | 新模块 | 低 | CMOS |
| F6 | 关机 / 重启 | 新模块 | 低 | ACPI / QEMU 端口 |

**合并建议**：
- H8 随批次 A 的 task.c 改动顺带清
- H3 已在批次 A.5
- H9 已在批次 B.6
- H4 已在批次 C.5

---

## 四、基础设施 Backlog（A 剩余）

| 编号 | 问题 | 优先级 |
|---|---|---|
| A2 | 进程数上限 / pid 复用 | 低 |
| A3 | 内核抢占 | 低 |
| A4 | 多核 SMP | 低（大重构） |

---

## 五、推荐执行顺序

```
1. 批次 A（dev 扩权 + tty + 串口 + 清 H3/H8）   约 1~2 天
2. 批次 B（slot + 清 H9）                        约 2~3 天
3. 批次 C（前台/信号/pipe/孤儿/清 H4）           约 1 周
4. 加固 backlog 按需穿插
5. 批次 D（graphics）                            远期
6. 批次 E（net / security）                      远期
```

---

## 六、文件位置

建议放 `TODO.md`。当前对话里讨论过的"完整 OS 子系统地图"（对象型 / 服务型 / 基础设施的分层）可以另存为 `docs/architecture.md` 或 `ARCHITECTURE.md`，作为设计参考。

---

要不要现在把这份 TODO 落成实际文件？还是先看别的？










## 当前更新的 Backlog

### 待办

| 编号 | 问题 | 位置 | 优先级 | 备注 |
|---|---|---|---|---|
| H1.B | 异常表（用户访问识别） | `isr_handler` + stub | 低 | 按需分页 / mmap / SMP 前 |
| H5 | `vmm_map_user_page` 不检查重复映射 | `vmm.c` | 低 | **本次处理** |
| H6 | `sys_spawn` 失败路径与 `task_create` 一致性 | `syscall.c` | 低 | 核对过两条失败路径，均干净；需具体场景才能确认 |
| H7 | 两层卷表示（volume vs fat32_volume）命名区分 | `volume.c` / `fat32.c` | 低 | 无实际影响 |
| H10 | `wake_up_waiters` 里 `wait_target==NULL` 模糊 | `task.c` | 低 | 保留 + 补注释 |
| H14 | `acpi_poweroff` 遍历 SLP_TYPa 候选值 | `acpi.c` | 低 | 已知简化，等 AML 解析器 |
| H15 | ACPI 表校验和（RSDT/XSDT 内部表） | `acpi.c` | 低 | 表损坏时可能崩 |
| H16 | XSDT 表地址 > 4GB 跳过 | `acpi.c` | 低 | UEFI 64 位系统找不到 FADT |
| F8 | 内核堆 > 2048 | `heap.c` | 中 | 需要时再做 |
| F10 | FAT32 数据扇区缓存 | `fat32.c` | 低 | FAT 表已有单槽缓存，数据扇区没有 |

### 已修 / 已实现（从 backlog 移除）

- ~~H8~~ `user_stack_phys` 字段不存在
- ~~H11~~ `filesz > memsz` 检查已在
- ~~H12~~ `vaddr + memsz` 溢出检查已在
- ~~H13~~ `fs_open` 目录返回 `EISDIR` 已在
- ~~F5~~ RTC 已做
- ~~F6~~ 关机 / 重启已做
- ~~F9~~ FAT32 LFN 已实现
- ~~H5~~ `vmm_map_user_page` 已有重复映射检查和旧映射保留
- ~~H15~~ ACPI RSDT/XSDT/FADT checksum 已检查
- ~~H16~~ XSDT 地址 > 4GB 已跳过
- ~~F8~~ 内核 heap 大对象路径已支持，单对象上限 4MB
- ~~H6~~ `sys_spawn` 失败路径已核对，当前清理路径一致
- ~~H10~~ `wait_target == NULL` 通配语义已补注释

### 字段说明

- H 前缀：加固项（防御 / 正确性 / 边界）
- F 前缀：功能项（新能力）
- 优先级：低 = 不主动做，遇到再做；中 = 到某规模前必做

---

## 2026-11-22 修复批次

### 第一批：低风险正确性（`fix/low-risk-correctness`）

> init：用户态 `/INIT` 已作为 PID 1 启动，负责拉起 WM/DESKTOP/DHCP；内核不再直接创建这些服务，交互 Shell 由桌面 Terminal 启动。
>
> 另外修复：进程退出时不再把 shm/filemap 共享页当私有页释放，避免 desktop/WM 重启后使用悬空页。

- [x] K4：`sys_mmap(MAP_FILE)` 拒绝非页对齐 offset 和越界 offset
- [x] K5：旧版 `spawn_params` 缺省字段初始化为 INHERIT/-1
- [x] U1：`term_resize` 用进程号生成唯一 shm 名
- [x] U10：目录重复项从 `break` 改为 `continue`
- [x] U11：`WM_REQ_SET_CURSOR` 更新同一进程全部窗口
- [x] U15：`shm_layout.h` 增加 `_Static_assert`
- [x] U16：`make run` 改为硬盘镜像，新增 `make run-iso`
- [x] K7/U13/U14：注释和 `ufont_width` 契约修正
- [x] U17：任务栏点击 tab 条目改为 `activate_tab`，避免多个 tab 叠放/整组消失
- [x] U18：任务栏窗口列表按 `tab_seq` 排序，修复 tab2/tab1/tab3 顺序错乱
- [x] U19：关闭 tab 时仅在关闭当前 tab 后切换剩余 tab，避免误切换/整组消失
- [x] U20：新建 tab 的 WM owner_pid 改为子 TERM pid，避免父 TERM 退出时 cleanup 误删后续 tab
- [x] U21：桌面启动的 Terminal 窗口 owner_pid 改为 TERM pid；desktop 重启不再清掉已打开终端
- [x] U22：进程退出只释放私有页，保留 shm/filemap 共享页；desktop 重启不再访问悬空页
- [x] U23：WM 状态快照到 `wm-state` shm，并复用旧 `wm-inbox`；WM 重启后恢复仍存活的客户端窗口

### 后续批次

- [x] U2：PTY master 的 slave EOF 检测
- [x] U3：WM `push_window_list` / `send_event` 的 pipe 满保护
- [x] U5/U6：桌面图标和文字绘制的 `ph` 边界检查
- [x] U7：shm counter 的 i386 原子性（32 位 counter + padding）
- [x] U8：`toggle_safeguard` 关闭右键菜单
- [x] U9：稳定窗口 ID，避免 slot 复用误操作
- [ ] U12：resize 失败路径的 shm 清理/ack
- [ ] K1/K2：TCP 流控和 accept 队列泄漏
- [ ] K6：`kfree` double-free 检测（加固，暂缓）

---

## 2026-12-13 窗口透明度批次（`fix/wm-alpha`）

> 现象：半透明窗口拖动几次后直接变成不透明；拖动/重绘时残留旧画面（残影）。
> 根因：合成缓冲里的半透明窗口是"窗口像素 × 桌面"混合后的结果，但有两处
> 快路径把它当成不透明像素处理 —— (1) 应用发布脏区且未被遮挡时直接
> `memcpy` 进合成缓冲；(2) 拖动时 `move_rect_back` 整块搬移已合成的像素。
> 前者覆盖掉混好的桌面（透明度丢失），后者把旧位置下的桌面一起搬走（残影）。

- [x] W1：删除窗口渲染拆分 `render_win_decor`（只画外框）与 `render_win_frame`（外框+黑底），客户区合成独立进行
- [x] W2：`blit_shm_to_back` 增加 alpha 参数；应用缓冲小于窗口时按同 alpha 补黑底条带
- [x] W3：应用脏区快路径对半透明窗口改走 `redraw_region` 完整合成，修复透明度丢失
- [x] W4：`drag_window_move` 对半透明窗口走旧/新位置完整重绘，修复拖动残影
- [x] W5：新建窗口首次绘制走完整合成（半透明窗口不再以不透明黑框出现），并把 `set_focus` 提到绘制前
- [x] W6：`wm_set_alpha_request` 新增 `content_alpha`（`WM_ALPHA_SAME` 表示与外框一致），WM 状态快照版本升到 2
- [x] W7：`photos` 支持 `photos <文件> [外框alpha] [内容alpha]`，`desktop_wm.h` 增加 `wm_set_window_alpha_ex`

### 拖动性能批次（同一分支）

- [x] W8：拖动开始时把"外框装饰 + 客户区内容"按各自 alpha 预乘成一张 ARGB 图层（`g_drag_layer`），拖动中每个位置只做一次 src-over 混合；旧位置用 `redraw_region` 擦除（`g_dragging` 跳过窗口自身）
- [x] W9：缓存失效条件：松手 / 窗口销毁 / 尺寸或 alpha 变化 / 部分离屏时直接回退完整重绘
- [x] W10：快速路径下重新压回覆盖窗口之上的 dock / 菜单（无边框窗口直接按 alpha 贴图）

---

## 2026-12-13 桌面/Shell 体验批次

### 1. 任务栏与开始按钮

- [x] D1：移除托盘网络信号图标（`draw_tray_icon_network`），托盘整块只开音量面板
- [x] D2：开始按钮改为 Win11 四格徽标图标（`fm_icon_start`，18px）

### 2. Shell：Get-ChildItem

- [x] S1：删除 `ls`（含 `-l`），新增 `Get-ChildItem`，别名 `gci` / `dir` / `childitem`（大小写不敏感）
- [x] S2：支持 `-Path` / `-LiteralPath` / `-Filter <wildcard>` / `-Recurse` / `-Depth <n>` /
      `-File` / `-Directory` / `-Name` / `-Force`，输出对齐 `Directory: / Mode / LastWriteTime / Length / Name` 表头
- [x] S3：`-Filter` 支持 `*` `?` 通配符；默认隐藏隐藏属性项，`-Force` 显示

### 3. File 窗口（浏览 + 搜索）

- [x] F1：`tools/svg2icons.py` 把 A:\DecoProj\icons 的 SVG 光栅化成 `user/fm_icons.h`
      （自写路径/圆弧/渐变光栅化，8x 超采样，0xAARRGGBB）
- [x] F2：顶栏拆成导航栏（40px）+ 命令栏（36px）：后退/前进/上一级/刷新 + 地址卡片 + 搜索卡片
- [x] F3：命令栏按钮：新建 / 复制 / 剪切 / 粘贴 / 重命名 / 删除 / 共享，带图标与可用态灰化，窄窗口自动只留图标
- [x] F4：目录历史栈（`hist[]`），后退/前进按栈回放；`fm_navigate` 统一入栈
- [x] F5：侧栏加"此电脑"，五项都用图标
- [x] F6：搜索：导航栏右侧搜索框，按当前目录递归搜索（最多 64 条，`*`/`?` 通配），
      结果可打开/复制/删除/重命名，Esc 或右侧 × 退出
- [x] F7：搜索态下 `fm_item_path` / `fm_collect_selection` 使用绝对路径，其它操作保持原语义

### 4. 全局热键

- [x] H1：WM 拦截 `Ctrl+Alt+R` / `Ctrl+Alt+E`，加 `WM_MOD_GLOBAL` 后转发给桌面（不要求桌面在焦点）
- [x] H2：桌面侧 `Ctrl+Alt+R` 打开运行框，`Ctrl+Alt+E` 新开 File 窗口

### 5. 个性化壁纸

- [x] P1：设置-个性化新增"壁纸"卡片：默认渐变 + `SYS:\SHARE` 与 `%USERPROFILE%\PICTURES` 里的 BMP
- [x] P2：选择后写入 `%USERPROFILE%\WALLPAPER.CFG`（路径或 `DEFAULT`）
- [x] P3：桌面启动时读取配置，并每 500ms 轮询一次，变化即重载壁纸

---

## 2026-12-13 文字与合成架构（对照 docs/text_render_roadmap.md）

### 阶段 0：ABI 冻结

- [x] `user/libtext/text.h`：`glyph_key`(+`glyph_metrics`/`text_cell`/`text_run`) 定稿，全部固定宽度
- [x] `_Static_assert` 锁定 key=12B / metrics=16B / cell=20B 及字段偏移，x64 布局不变

### 阶段 1：文字引擎

- [x] `ttf_font.c` 重写为"解析 + 展平 + 光栅化"内核，`ttf_render_glyph(cp,ppem,mode,xshift4,...)` 参数化
- [x] LEGACY / GRAY / LCD 三种输出形态；LEGACY 曲线参数不变，保证升级前后像素一致
- [x] advance 来自 `hmtx`（`ttf_advance_16_16`），不再硬编码 8/16
- [x] `kern` 表（format 0）查对：`ttf_kern_16_16`
- [x] `libtext/font.c`：4-way 集相联缓存，键含 face/cp/ppem/mode/phase，LRU 淘汰
- [x] 回退链显式化：DEFAULT.TTF → UNIFONT-17.HEX（按需加载）→ 内嵌 tofu
- [x] `unicode_font.c` 退化为适配层，删掉 coverage 的重复缓存
- [x] `text_shape()` 输出 16.16 分数定位

### 阶段 2：字形图集

- [x] `libtext/atlas.c`：1024×1024 8bpp、shelf 装箱、满时整代回收（统计记 evictions）
- [x] 度量与位图同槽（`text_cache_entry` 只存 key + 图集坐标 + metrics）
- [x] LCD 三相位掩膜（phase 0/1/2 各自一个 key），`xshift4` 子像素偏移
- [x] 三通道 gamma LUT（`text_set_gamma`）
- [x] `text_draw_run()` / `text_draw_text()`，稳态只查图集
- [x] 命中/未命中/淘汰/光栅化计数（`text_get_stats`）
- [x] 迁移 5 处 coverage 调用点到 stride 接口（mui/wm/desktop_gfx/term）

### 阶段 3：libdraw

- [x] `draw_target`（clip 栈、opaque/预乘两种目标）+ `draw_push_clip/pop`
- [x] 图元：`draw_fill_rect` / `fill_round_rect` / `fill_frame` / `line` / `image_argb(_alpha)`
- [x] 统一预乘 ARGB src-over；历史直通表面用 `draw_target_init_legacy` 退化为不透明
- [x] 迁移：`mui_draw_char`、`fm_blit_icon` / `panel_blit_icon`、WM `fill_rect_buf` / 标题文字、`gfx_draw_text`
- [x] 离屏图层：`draw_layer_begin/composite`

### 阶段 4：合成器（部分）

- [x] `libdraw/cmd.h/.c`：`draw_cmd_list` 命令列表（fill/text/glyph/end）+ 客户端记录 + 执行端
- [x] `wm_proto.h` `WM_FLAG_CMD`；`shm_layout.h` `shm_total_size_cmd`/`shm_cmd_area`
- [x] WM：CMD 窗口在 `blit_shm_to_back` 里执行命令（客户区坐标 + 偏移 + 裁剪），强制走完整合成
- [x] `wm_state` 版本 3 记录 `cmd_mode`，WM 重启后仍能恢复
- [x] `user/drawcmd_test.c`：整窗只用命令绘制（验证路径）
- [ ] 字形图集改系统共享 shm + 按 key 引用计数（跨进程原子认领，缺编译/运行环境未落地）

### 阶段 5：后端抽象

- [x] `strcut draw_backend { name, present, flush, fill_rect }` + `draw_backend_bind_cpu`
- [x] CPU backend：行拷贝上屏 + 脏区回调（复用 `mark_flush`）
- [x] WM 的 `blit_back_to_fb` 改走 backend，不再直接写 fb

### 阶段 6：体验补齐（除运行时 SVG）

- [x] `%USERPROFILE%\TEXT.CFG`：`lcd=` / `gamma=r,g,b` / `dpi=`，`text_init` 自动读取
- [x] 设置-个性化新增文字渲染胶囊：灰度 / ClearType、96/120 DPI，写入配置
- [x] `text_ppem_from_points`、`text_hit_index`、`text_caret_x`（从 run 度量做命中/光标）
- [ ] 运行时 SVG 渲染器接入 libdraw（本批推迟，理由见路线图备注）

---

## 2026-12-19 修复批次：拖动缝隙 + 开始菜单设置/控件库打不开

- [x] B1：NORMAL 窗口垂直外框高度 `ch + TITLE_H + 2*BORDER` → `ch + TITLE_H + BORDER`
      （客户区底边与 2px 底边框之间原来露 2 行桌面，拖动后 `redraw_region`
      重绘装饰+内容时这段无人填充，露出壁纸形成横向"缝隙"）；
      `blit_shm_to_back`/`render_win_frame`/`apply_resize`/`finish_resize`/
      `drag_cache_prepare`/`apply_maximized_state`/`maximize_window`/
      `unmaximize_window`/`make_app_window`/`handle_resize_request`/
      脏区快路径的可见高度同步改为 `- TITLE_H - BORDER`；`WM_STATE_VERSION` 升到 4，
      恢复窗口时 NORMAL 按 cw/ch 重新推导外框尺寸
- [x] B2：`desktop.c` 所有 `proc_spawn` 改走 `spawn_and_close()`（spawn 后立即
      `proc_close`，`PROC_MAX_HANDLES` 只有 8 个槽，之前每次启动应用泄漏一个句柄，
      开过几次应用后设置/控件库等全部启动失败）
- [x] B3：`wm_request` 的 `shm_name/ev_name` 与 `wm_state_entry`/`window` 的名字字段
      16 → 32 字节（`settings-ev-<4 位以上 pid>` 超过 16 字节会被截断，
      WM 找不到 event pipe 导致 `make_app_window` 返回 NULL）

---

## 2026-12-26 内置 Agent：Copilot（本地 GGUF 推理）

- [x] A1：下载 HuggingFace `bartowski/SmolLM2-135M-Instruct-GGUF` 的
      `SmolLM2-135M-Instruct-Q8_0.gguf`（144,811,360 字节，Apache-2.0）到
      `user/models/`；离线预计算系统提示 KV 到 `user/models/copilot.kv`
- [x] A2：`user/copilot.c` 自包含推理引擎：GGUF 解析（llama 架构、
      Q8_0 + F32 norm）、GPT-2 byte-level BPE 词表/merges、INT16 激活量化 × INT8
      权重定点矩阵乘（Q16.16，无浮点、无 libm）、RMSNorm 缩放防溢出、CORDIC RoPE、
      GQA + KV 缓存、SwiGLU、贪心解码 + 1.15 重复惩罚；不依赖外部库
- [x] A3：WinUI 风格聊天窗口（MethylUI）：流式输出、状态/进度、Clear/Send、
      Enter 发送、自动折行滚动、深色主题；启动时加载模型并显示进度
- [x] A4：开始菜单新增 “Copilot” 项；`SYSTEM_APPS` 安装到 `SYS:/SYSTEM/BIN/COPILOT`；
      镜像扩容 64MB → 384MB，新增 `/SYSTEM/MODELS/` 复制 GGUF 与 KV
- [x] A5：支持 `-DCOPILOT_HOST` 在 PC 上编译同一份代码，验证贪心输出
      （"Who are you?" → 正确自称 HeliumOS 助手），并用于 `dumpkv` 生成 KV

---

## 2026-12-31 Copilot Agent 工具：允许智能体修改文件、执行命令

- [x] T1：`user/copilot.c` 新增 Agent 工具层（仅 OS 编译分支）：
      `tool_read_file` / `tool_write_file`（FS_O_CREAT|TRUNC/APPEND）/
      `tool_list_dir` / `tool_run_cmd`（PATH 解析与 shell 一致；spawn +
      pipe 捕获 stdout/stderr；stdin 置 NULL；10s 超时 proc_kill；
      输出上限 1KB；禁止派生 Copilot 自身防递归）
- [x] T2：模型动作协议：SYS_PROMPT 加入动作行说明；生成结束后扫描回答中的
      `RUN:` / `READ:` / `LIST:` / `DELETE:` / `WRITE:` / `APPEND:`（后两者
      跟随内容行直到单独一行 `END`），最多执行 4 个动作，结果以黄色
      "Tools" 轮显示在对话中
- [x] T3：用户命令（不经过模型，模型未加载也可用）：`/help` `/run`（或 `!<cmd>`）
      `/read` `/write <path> <text>` `/append` `/del` `/ls [path]`
- [x] T4：头部新增 "Tools: ON/OFF" 开关按钮（默认 ON），关闭后忽略模型动作行
      与用户命令；`run_ask` 重构为 `push_turn`/`turn_append`，命令执行期间
      g_busy 置位防重入
- [x] T5：用宿主模式重新生成 `user/models/copilot.kv`（90 个系统提示 token，
      hash 0x0A5B4E16），命中 KV 缓存后提问不再在线重算系统提示
- [x] T6：状态栏局部重绘（`ui_status_refresh` 只重绘变化文字区域，不整窗重绘）；
      修复无动作时状态停在 "Running tools..."；路径统一大写/分隔符（`tool_norm_path`）
- [x] T7：加载与响应提速：读模型去掉逐块 sleep；GGUF scale 查表；
      内核 PMM next-fit 分配、memcpy/memset 按字搬运、
      AHCI DMA 缓冲 64KB→512KB、FAT32 单次读上限 1MB；QEMU 下加载约 130s → 2~3s
- [x] T8：加载进度按 20% 步进刷新（原 1% 一刷在 WSLg/GTK 窗口后端每次
      触发整窗重绘并阻塞 vCPU，导致约 1%/s 且明显卡顿）；WSL GTK 窗口实测
      43s → 4.4s，Windows 原生 GTK 窗口 5s → 3.2s
- [x] T9：自然语言提示词工具请求（Run/Read/Write/Append/Create/Delete/List）
      映射为工具命令执行；`tool_run_cmd` 增加 ls/dir/pwd/rm/mkdir/touch 内建；
      模型动作行解析兼容大小写与 Markdown 前缀
- [x] T10：Copilot 输入框支持方向键光标移动（上/下到首尾，左/右逐字符，
      Delete/Backspace 在光标处编辑，超宽自动滚动）
- [x] T11：Kilo 增加 Markdown Preview 视图（Ctrl-P/Esc 切换，方向键/PgUp/PgDn
      滚动；支持标题、粗体/斜体、行内代码、代码块、列表/任务列表、引用、
      链接/图片、分隔线等渲染）
- [x] T12：Copilot 接入宿主机 llama-server（10.0.2.2:8080，Qwen2.5-Coder-7B
      等）：模型自主输出 ```tool JSON 调用工具，工具结果写回对话上下文并继续
      推理（多轮循环，历史跨轮保留）；移除固定提示词自然语言捷径；服务不可用
      时回退内置 SmolLM2（工具结果同样回填本地后续生成）

---

## 2027-01-01 用户控制：账户与分组管理

- [x] U1：`auth_proto.h` 扩展账户管理协议：改密 CHPASS、重置 RESET、删除 DELETE、
      禁用/启用 DISABLE/ENABLE、解锁 UNLOCK、查询 LIST、分组 GROUP_CREATE/
      DELETE/ADD/REMOVE；应答扩展账户/分组快照与扩展状态码
- [x] U2：`authd.c` 账户库升级 v4（兼容读取 v3 并自动迁移，首个账户移入 admin 组）：
      账户记录增加禁用 flags、附加组 groups[8]；内置分组表（admin=GID 1，
      新分组 GID 从 2000）；登录令牌携带附加组；禁用账户拒绝登录并返回
      AUTH_ST_DISABLED
- [x] U3：AUTH 新增匿名管理通道（AUTH 句柄 2/3）：init 创建并精确继承给
      DESKTOP 槽位 7/8，DESKTOP 转交 SETTINGS；AUTH 按请求 pid 的内核 euid
      校验管理员（euid 0 或 admin 组成员），修改密码需旧密码，写操作保护
      自身/最后一个启用管理员不被删除、禁用或降权
- [x] U4：`settings.c` 新增“用户控制”导航页：账户/分组查询列表、账户详情、
      修改密码、重置密码、新建用户、禁用/启用、解锁、删除账户、新建/删除
      分组、添加/移除成员；ContentDialog 顺序输入与状态提示；桌面与“关于”
      打开的设置继承管理通道，其它入口启动时提示服务不可用
- [x] U5：`logon.c` 识别禁用账户；`docs/permissions.md` 更新账户库 v4、
      管理员模型、管理通道与操作权限表

## 2027-01-01 账户管理与令牌安全修复

- [x] F1：`CREATE` 在账户库非空时改为校验管理员（`euid==0` 或 `admin` 组成员），
      SETTINGS 通过匿名管理通道以已登录管理员身份创建第二名及后续账户，
      登录界面/切换用户/多会话可用；LOGON 仍只在首次启动（空库）创建首个账户
- [x] F2：`sys_token_grant` 增加权限检查：只有 `CAP_AUTH_SERVICE` 或 root 可把
      自持令牌授予任意目标；其它进程（LOGON）只允许转交 init（PID 1, euid 0），
      同一令牌重复转交幂等返回已有槽位，不能向任意 PID 扩散或灌满 init 令牌槽
- [x] F3：`task_create` 不再把令牌句柄安装到子进程槽位 0；子进程只在 spawn 时
      从令牌派生 uid/gid/groups 到 `task_cred`，普通用户进程不持有令牌句柄；
      init 登录终端显式 `spawn_token=-1`，桌面仍由 init 按会话令牌槽位派生凭证
- [x] F4：WSL `make` 编译通过（kernel + 全部用户态 + 镜像）
