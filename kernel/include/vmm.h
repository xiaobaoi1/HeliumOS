#ifndef VMM_H
#define VMM_H

#include <stdint.h>

#define PAGE_SIZE 4096
#define PAGE_SHIFT 12

#define PTE_PRESENT 0x001
#define PTE_WRITE   0x002
#define PTE_USER    0x004

/* 高半核 2GB/2GB 布局：
 *   用户空间     0x40000000..0x7FFFFFFF
 *   内核直接映射 0x80000000..0xBFFFFFFF（物理 0..1GB）
 *   kmap 窗口    0xC0000000..0xDFFFFFFF
 *   递归页表     0xFFC00000..0xFFFFFFFF */

/* 内核空间：高 2GB (0x80000000 - 0xFFFFFFFF) */
#define KERNEL_SPACE_START 0x80000000
#define KERNEL_SPACE_END   0xFFFFFFFF

/* 用户空间：低 2GB 中的现有程序区 (0x40000000 - 0x7FFFFFFF) */
#define USER_SPACE_START   0x40000000
#define USER_SPACE_END     0x7FFFFFFF

/* 内核页目录项：PDE 512..1023 由所有进程共享 */
#define KERNEL_PDE_START   512
#define KERNEL_PDE_COUNT   512
#define USER_PDE_COUNT     512

/* framebuffer 用户映射保留区：避免用户 mmap 占用该地址。 */
#define FB_USER_BASE       0x70000000u
#define FB_USER_MAX_SIZE   (32u * 1024u * 1024u)

void vmm_init(void);

/* 创建用户进程页目录（复制内核的前 256 项） */
uint32_t *vmm_create_process_page_directory(void);
struct vma;
/* vma_list 用于跳过 shm/filemap 共享页；只释放进程私有页。
 * 必须在 vma_free_all() 之前调用。传 NULL 时释放所有用户页。 */
void vmm_free_process_address_space(uint32_t *pgd, struct vma *vma_list);

/* 在用户页目录中映射虚拟地址到物理地址 */
void vmm_map_user_page(uint32_t *pgd, uint32_t virt, uint32_t phys, uint32_t flags);
/* 取消映射用户空间虚拟地址（用于收缩堆） */
void vmm_unmap_user_page(uint32_t *pgd, uint32_t virt);
/* 获取虚拟地址对应的物理地址（在指定页目录中） */
uint32_t vmm_get_phys(uint32_t *pgd, uint32_t virt);
/* 统计页目录中当前映射的用户页数（共享映射按每个进程分别计数） */
uint32_t vmm_count_user_pages(uint32_t *pgd);

/* ---------- 地址空间引用计数（多线程共享 pgd） ----------
 * 线程与进程共享页目录/VMA；最后一个引用释放时才真正销毁地址空间。
 * vma 指针随 vma_insert/vma_remove 更新，保证释放时使用最新链表。 */
void vmm_as_register(uint32_t *pgd, struct vma *vma);
void vmm_as_update(uint32_t *pgd, struct vma *vma);
int  vmm_as_ref(uint32_t *pgd);
/* 返回 1 = 最后一个引用，*vma_out 为链表头，由调用者释放。 */
int  vmm_as_release(uint32_t *pgd, struct vma **vma_out);

/* kmap 在 kmap 窗口新建 PDE 后，把它同步到所有已登记的进程页目录。 */
void vmm_sync_kernel_pde(uint32_t pde_idx);

#endif