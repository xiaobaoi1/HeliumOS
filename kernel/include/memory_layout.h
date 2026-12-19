#ifndef MEMORY_LAYOUT_H
#define MEMORY_LAYOUT_H

#include <stdint.h>

/*
 * 高半核地址布局约定。
 *
 * 最终目标（2GB/2GB 划分）：
 *   用户空间      0x40000000..0x7FFFFFFF
 *   内核直接映射  0x80000000..0xBFFFFFFF  -> 物理 0..1GB
 *   kmap 窗口     0xC0000000..0xDFFFFFFF
 *   递归页表      0xFFC00000..0xFFFFFFFF
 *
 * P0/P1 阶段内核仍按恒等映射运行，因此 KERNEL_PHYS_OFFSET 暂为 0。
 * 切换到高半核启动时，只需把 KERNEL_PHYS_OFFSET 改为 KERNEL_VIRT_BASE，
 * 所有 PHYS_TO_VIRT/VIRT_TO_PHYS 调用点即可统一切换。
 */
#define KERNEL_VIRT_BASE      0x80000000u
#define KERNEL_PHYS_OFFSET    0u

#define KERNEL_LINK_BASE      (KERNEL_VIRT_BASE + 0x00100000u)
#define KMAP_VIRT_BASE        0xC0000000u
#define KMAP_VIRT_END         0xE0000000u
#define RECURSIVE_PD_VADDR    0xFFC00000u

/*
 * 物理地址 <-> 内核直接映射虚拟地址。
 * pmm_alloc_*() 返回物理地址；CPU 访问内核动态内存时必须经 PHYS_TO_VIRT。
 */
#define PHYS_TO_VIRT(p)       ((void*)((uint32_t)(p) + KERNEL_PHYS_OFFSET))
#define VIRT_TO_PHYS(v)       ((uint32_t)(v) - KERNEL_PHYS_OFFSET)

#endif
