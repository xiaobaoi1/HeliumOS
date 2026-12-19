#include <vmm.h>
#include <memory_layout.h>
#include <pmm.h>
#include <printf.h>
#include <stddef.h>
#include <vma.h>

/* 取消注释可打开 VMM 映射调试日志 */
// #define DEBUG_VMM

extern uint32_t page_directory[1024];

void vmm_init(void) {
    /* 高半核启动阶段已经由 start.asm 建立 0x80000000 直接映射。
     * 这里补上递归页表映射，方便内核代码通过 0xFFC00000 访问页表。 */
    uint32_t pd_phys = VIRT_TO_PHYS(page_directory);

    page_directory[1023] = pd_phys | PTE_PRESENT | PTE_WRITE;

    /* 刷新 TLB */
    __asm__ volatile("mov %%cr3, %%eax; mov %%eax, %%cr3" :: "a"(pd_phys));

    kprintf("[VMM] Direct map: 0x80000000..0xBFFFFFFF. Kmap: 0xC0000000..0xE0000000.\n");
    kprintf("[VMM] User space: 0x40000000..0x7FFFFFFF.\n");
}

/* 创建用户进程页目录 */
uint32_t *vmm_create_process_page_directory(void) {
    /* 1. 分配一个物理页作为新页目录 */
    uint32_t new_pgd_phys = pmm_alloc_page();
    if (!new_pgd_phys) {
        kprintf("[VMM] ERROR: Failed to allocate page directory for process.\n");
        return NULL;
    }
    uint32_t *new_pgd = (uint32_t*)PHYS_TO_VIRT(new_pgd_phys);

    /* 2. 清空用户 PDE（0..511） */
    for (int i = 0; i < KERNEL_PDE_START; i++) {
        new_pgd[i] = 0;
    }

    /* 3. 复制内核 PDE（512..1023：直接映射、kmap、递归页表） */
    uint32_t *kernel_pgd = page_directory;
    for (int i = KERNEL_PDE_START; i < 1024; i++) {
        new_pgd[i] = kernel_pgd[i];
    }

    /* 4. 递归 PDE 必须指向本进程页目录自身，而不是内核页目录 */
    new_pgd[1023] = new_pgd_phys | PTE_PRESENT | PTE_WRITE;

    #ifdef DEBUG_VMM
    kprintf("[VMM] New process page directory created at %p.\n", new_pgd);
    #endif
    return new_pgd;
}

/* 映射用户空间虚拟地址到物理地址（仅允许 USER_SPACE_START..USER_SPACE_END） */
void vmm_map_user_page(uint32_t *pgd, uint32_t virt, uint32_t phys, uint32_t flags) {
    if (!pgd) return;
    if (virt < USER_SPACE_START || virt > USER_SPACE_END) {
        kprintf("[VMM] WARNING: Trying to map non-user address 0x%x.\n", virt);
        return;
    }
    flags |= PTE_USER;

    uint32_t pde_idx = virt >> 22;          /* 高 10 位 */
    uint32_t pte_idx = (virt >> 12) & 0x3FF; /* 中间 10 位 */

    uint32_t *pde = &pgd[pde_idx];
    uint32_t *ptable = NULL;

    /* 检查页表是否存在 */
    if (*pde & PTE_PRESENT) {
        /* 页表已存在，获取其物理地址 */
        uint32_t ptable_phys = *pde & 0xFFFFF000;
        ptable = (uint32_t*)PHYS_TO_VIRT(ptable_phys);
    } else {
        /* 分配一个新的页表 */
        uint32_t ptable_phys = pmm_alloc_page();
        if (!ptable_phys) {
            kprintf("[VMM] ERROR: Failed to allocate page table.\n");
            return;
        }
        /* 清零页表 */
        uint32_t *ptable_virt = (uint32_t*)PHYS_TO_VIRT(ptable_phys);
        for (int i = 0; i < 1024; i++) {
            ptable_virt[i] = 0;
        }
        /* 设置页目录项 */
        *pde = ptable_phys | PTE_PRESENT | PTE_WRITE | PTE_USER;
        ptable = ptable_virt;
    }

    /* H5: 检查重复映射。已映射时保持旧映射并警告——
     * 覆盖会丢失旧 phys 引用，造成永久泄漏。 */
    if (ptable[pte_idx] & PTE_PRESENT) {
        kprintf("[VMM] WARNING: remap virt 0x%x "
                "(old phys 0x%x, requested 0x%x) — kept old\n",
                virt,
                ptable[pte_idx] & 0xFFFFF000,
                phys & 0xFFFFF000);
        return;
    }

    /* 设置页表项 */
    ptable[pte_idx] = (phys & 0xFFFFF000) | (flags & 0xFFF) | PTE_PRESENT;
    #ifdef DEBUG_VMM
    kprintf("[VMM] Map: virt 0x%x -> phys 0x%x, PDE=0x%x, PTE=0x%x\n",
        virt, phys, *pde, ptable[pte_idx]);
    #endif

    /* 刷新 TLB（可选） */
    __asm__ volatile("invlpg (%0)" :: "r"(virt));
}

// 在 vmm.c 中添加：
void vmm_unmap_user_page(uint32_t *pgd, uint32_t virt) {
    if (!pgd) return;
    if (virt < USER_SPACE_START || virt > USER_SPACE_END) return;
    uint32_t pde_idx = virt >> 22;
    uint32_t pte_idx = (virt >> 12) & 0x3FF;
    uint32_t pde = pgd[pde_idx];
    if (!(pde & PTE_PRESENT)) return;
    uint32_t *ptable = (uint32_t*)PHYS_TO_VIRT(pde & 0xFFFFF000);
    if (!(ptable[pte_idx] & PTE_PRESENT)) return;
    ptable[pte_idx] = 0;  // 清除页表项
    __asm__ volatile("invlpg (%0)" :: "r"(virt)); // 刷新 TLB
}

uint32_t vmm_get_phys(uint32_t *pgd, uint32_t virt) {
    if (!pgd || virt < USER_SPACE_START || virt > USER_SPACE_END) return 0;
    uint32_t pde_idx = virt >> 22;
    uint32_t pte_idx = (virt >> 12) & 0x3FF;

    uint32_t pde = pgd[pde_idx];
    if (!(pde & PTE_PRESENT)) {
        return 0;
    }

    uint32_t *ptable = (uint32_t*)PHYS_TO_VIRT(pde & 0xFFFFF000);
    uint32_t pte = ptable[pte_idx];
    if (!(pte & PTE_PRESENT)) {
        return 0;
    }

    return (pte & 0xFFFFF000) + (virt & 0xFFF);
}

/* ---------- 地址空间引用计数（多线程共享 pgd） ---------- */
#define VMM_AS_MAX 64
struct vmm_as {
    uint8_t      used;
    uint32_t    *pgd;
    struct vma  *vma;
    int          refs;
};
static struct vmm_as g_as[VMM_AS_MAX];

static struct vmm_as *as_find(uint32_t *pgd) {
    for (int i = 0; i < VMM_AS_MAX; i++)
        if (g_as[i].used && g_as[i].pgd == pgd) return &g_as[i];
    return NULL;
}

static struct vmm_as *as_alloc(uint32_t *pgd, struct vma *vma, int refs) {
    for (int i = 0; i < VMM_AS_MAX; i++) {
        if (g_as[i].used) continue;
        g_as[i].used = 1;
        g_as[i].pgd = pgd;
        g_as[i].vma = vma;
        g_as[i].refs = refs;
        return &g_as[i];
    }
    return NULL;
}

/* kmap 窗口是内核高半核共享区域；如果进程创建后才新建 kmap PDE，
 * 需要同步到已存在的进程页目录。 */
void vmm_sync_kernel_pde(uint32_t pde_idx) {
    if (pde_idx >= 1024) return;
    uint32_t value = page_directory[pde_idx];
    for (int i = 0; i < VMM_AS_MAX; i++) {
        if (!g_as[i].used || !g_as[i].pgd) continue;
        if (g_as[i].pgd == page_directory) continue;
        g_as[i].pgd[pde_idx] = value;
    }
}

void vmm_as_register(uint32_t *pgd, struct vma *vma) {
    if (!pgd) return;
    struct vmm_as *as = as_find(pgd);
    if (as) {
        as->refs++;
        as->vma = vma;
        return;
    }
    as_alloc(pgd, vma, 1);
}

void vmm_as_update(uint32_t *pgd, struct vma *vma) {
    struct vmm_as *as = as_find(pgd);
    if (as) as->vma = vma;
}

int vmm_as_ref(uint32_t *pgd) {
    if (!pgd) return -1;
    struct vmm_as *as = as_find(pgd);
    if (as) { as->refs++; return 0; }
    /* 未登记（异常路径）：按两个引用登记，避免提前释放。 */
    return as_alloc(pgd, NULL, 2) ? 0 : -1;
}

int vmm_as_release(uint32_t *pgd, struct vma **vma_out) {
    if (vma_out) *vma_out = NULL;
    if (!pgd) return 1;
    struct vmm_as *as = as_find(pgd);
    if (!as) return 1;
    as->refs--;
    if (as->refs > 0) return 0;
    if (vma_out) *vma_out = as->vma;
    as->used = 0;
    as->pgd = NULL;
    as->vma = NULL;
    as->refs = 0;
    return 1;
}

uint32_t vmm_count_user_pages(uint32_t *pgd) {
    if (!pgd) return 0;

    uint32_t count = 0;
    for (uint32_t i = 0; i < USER_PDE_COUNT; i++) {
        if (!(pgd[i] & PTE_PRESENT)) continue;

        uint32_t *ptable = (uint32_t*)PHYS_TO_VIRT(pgd[i] & 0xFFFFF000);
        for (uint32_t j = 0; j < 1024; j++) {
            if ((ptable[j] & (PTE_PRESENT | PTE_USER)) ==
                (PTE_PRESENT | PTE_USER))
                count++;
        }
    }
    return count;
}


static int page_is_shared(struct vma *vma_list, uint32_t page) {
    for (struct vma *v = vma_list; v; v = v->next) {
        if (page < v->start || page >= v->end) continue;
        if (v->shm || v->filemap) return 1;
    }
    return 0;
}

void vmm_free_process_address_space(uint32_t *pgd, struct vma *vma_list) {
    if (!pgd) return;
    for (int i = 0; i < USER_PDE_COUNT; i++) {
        if (pgd[i] & PTE_PRESENT) {
            uint32_t pt_phys = pgd[i] & 0xFFFFF000;
            uint32_t *pt = (uint32_t*)PHYS_TO_VIRT(pt_phys);
            for (int j = 0; j < 1024; j++) {
                if (!(pt[j] & PTE_PRESENT)) continue;
                uint32_t page = (uint32_t)i * 0x400000u + (uint32_t)j * 0x1000u;
                if (page_is_shared(vma_list, page)) continue;
                pmm_free_page(pt[j] & 0xFFFFF000);
            }
            pmm_free_page(pt_phys);
        }
    }
    pmm_free_page(VIRT_TO_PHYS(pgd));
}