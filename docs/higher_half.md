# 高半核内存布局

本文记录 HeliumOS 从低端恒等映射内核迁移到高半核内核的地址空间约定和迁移阶段。

## 目标布局

采用 2GB/2GB 划分：

```text
0x40000000..0x7FFFFFFF  用户空间（1GB）
0x80000000..0xBFFFFFFF  内核直接映射物理内存 0..1GB
0xC0000000..0xDFFFFFFF  kmap / MMIO 窗口（512MB）
0xE0000000..0xFFBFFFFF  预留
0xFFC00000..0xFFFFFFFF  递归页表映射（PDE 1023）
```

内核代码链接在高地址，低端只保留启动段：

```text
低端启动段    物理 0x00100000 附近（multiboot2 header、启动入口、临时栈）
高半核主体    虚拟 0x80100000 附近（.text/.rodata/.data/.bss）
```

最终常量定义在 `kernel/include/memory_layout.h`。

## 地址转换约定

```text
pmm_alloc_page() / pmm_alloc_pages() 返回物理地址
PHYS_TO_VIRT(phys) 用于 CPU 访问内核直接映射内存
VIRT_TO_PHYS(virt) 用于把内核直接映射地址转回物理地址
```

页表项、DMA 描述符、PRDT、设备寄存器中的地址仍然使用物理地址；CPU 访问动态内存、任务内核栈、用户页内容时必须使用 `PHYS_TO_VIRT`。

`vmm` 的 `pgd` 在 C 代码中统一为内核虚拟地址；写入 CR3 时转换为物理地址。

## 当前实现状态

已经完成高半核第一阶段：

```text
低端 .boot 启动段 -> 建立直接映射 -> 跳转 0x80102000
内核直接映射 0x80000000..0xBFFFFFFF -> 物理 0..1GB
kmap 窗口 0xC0000000..0xE0000000
用户空间 0x40000000..0x7FFFFFFF
进程页目录：用户 PDE 0..511，内核 PDE 512..1023
CR3/TSS/任务内核栈使用高半核地址
VGA、ACPI EBDA/ROM 走 PHYS_TO_VIRT
HDA MMIO 走 kmap
```

QEMU 1GB 内存下已验证启动到登录终端、DEVMGR 和用户态 `drvprobe`。
高半核之后用户空间从 `0x40000000` 开始，NULL/低地址页始终未映射；
同时 `copy_from_user`/`copy_to_user` 现在也会拒绝用户空间之外的地址。

## 迁移阶段

### P0：地址布局和审计

- 冻结地址布局；
- 新增 `memory_layout.h`；
- 审计 `pmm_alloc_*`、`(void*)phys`、硬编码地址和页表访问。

### P1：等价替换

- 引入 `PHYS_TO_VIRT` / `VIRT_TO_PHYS`；
- 在 `KERNEL_PHYS_OFFSET = 0` 的等价配置下替换所有物理指针访问；
- 保持现有低端内核行为和测试完全不变。

### P2：高半核链接和启动

- 修改 `linker.ld`：低端启动段 + 高半核主体；
- 修改 `start.asm`：建立直接映射、切换页目录、跳转高半核入口；
- 修改 `pmm_init`：内核符号需要 `VIRT_TO_PHYS`；
- 修改内核栈、TSS、CR3 的高地址语义。

### P3：用户地址空间和 VMM

- 内核 PDE 512..1023，用户 PDE 0..511；
- `vmm_create_process_page_directory()`、`vmm_count_user_pages()`、
  `vmm_free_process_address_space()` 的 PDE 边界同步修改；
- 用户地址边界改为 `0x40000000..0x7FFFFFFF`；
- `FB_USER_BASE` 从 `0xB0000000` 调整到用户空间内；
- 修正 `vma_node_bad()`、`syscall.c`、`isr.c` 的地址判断。

### P4：MMIO、DMA 和低端物理访问

- kmap 窗口迁移到高半核区域；
- 新 kmap PDE 同步到已有进程页目录；
- 驱动区分 DMA 物理地址和 CPU 虚拟地址；
- VGA、ACPI BIOS/EBDA 等低端物理访问改用 `PHYS_TO_VIRT`/`kmap`；
- PCI BAR 不再依赖恒等映射判断。

### P5：移除低端恒等映射

- 启动完成跳到高半核后删除低端启动映射；
- 用户页目录不包含低端内核映射；
- 更新文档和回归测试。
