#include <isr.h>
#include <syscall.h>
#include <scheduler.h>
#include <task.h>
#include <printf.h>
#include <stddef.h>
#include <keyboard.h>
#include <io.h>
#include <signal.h>
#include <panic.h>
#include <extable.h>
#include <vma.h>
#include <vmm.h>
#include <shm.h>
#include <string.h>
#include <pmm.h>
#include <memory_layout.h>
#include <irq.h>
#include <file_map.h>
#include <random.h>

extern void sleep_tick(void);


/* 页错误按需分配。
 * 覆盖：
 *   - 用户态访问 lazy 页（brk 扩展 / VMA 未映射）
 *   - 内核态 copy_from_user/copy_to_user 访问 lazy 用户页
 * 返回 0 表示已映射（iret 重试），-1 表示无法恢复。 */
static int handle_page_fault(struct task *cur, uint32_t fault_addr,
                              uint32_t err_code) {
    int present = err_code & 1;
    int write   = err_code & 2;
    int user    = err_code & 4;

    if (!user && (fault_addr < USER_SPACE_START ||
                  fault_addr > USER_SPACE_END)) return -1;
    if (present) return -1;

    struct vma *v = vma_find(cur, fault_addr);
    int is_heap = (fault_addr >= cur->heap_base &&
                   fault_addr < cur->heap_brk);
    if (!v && !is_heap) return -1;

    if (user && v) {
        if (write && !(v->flags & VMA_WRITE)) return -1;
        if (!write && !(v->flags & VMA_READ)) return -1;
    }

    uint32_t page = fault_addr & ~0xFFF;
    uint32_t pte_flags = PTE_USER;

    if (v && v->shm) {
        /* 共享映射：从 shm 页数组取/分配 */
        uint32_t page_idx = (fault_addr - v->start) / 0x1000 + v->shm_offset;
        if (page_idx >= v->shm->num_pages) return -1;

        uint32_t phys = v->shm->pages[page_idx];
        if (!phys) {
            phys = pmm_alloc_page();
            if (!phys) return -1;
            memset(PHYS_TO_VIRT(phys), 0, 4096);
            v->shm->pages[page_idx] = phys;
        }

        if (v->flags & VMA_WRITE) pte_flags |= PTE_WRITE;
        vmm_map_user_page(cur->pgd, page, phys, pte_flags);
        return 0;
    }

    if (v && v->filemap) {
        uint32_t page_idx = v->filemap_offset + (fault_addr - v->start) / 0x1000;
        uint32_t phys = file_map_get_page(v->filemap, page_idx);
        if (!phys) return -1;

        if (v->flags & VMA_WRITE) pte_flags |= PTE_WRITE;
        vmm_map_user_page(cur->pgd, page, phys, pte_flags);
        return 0;
    }

    /* 私有 / heap：独立分配 */
    uint32_t phys = pmm_alloc_page();
    if (!phys) return -1;
    memset(PHYS_TO_VIRT(phys), 0, 4096);

    if (v) {
        if (v->flags & VMA_WRITE) pte_flags |= PTE_WRITE;
    } else {
        pte_flags |= PTE_WRITE;
    }
    vmm_map_user_page(cur->pgd, page, phys, pte_flags);
    return 0;
}

/* 异常处理 */
void isr_handler(struct registers *regs) {
    uint32_t cr2 = 0;
    __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));

    int from_user = (regs->cs & 3) == 3;
    struct task *cur = get_current_task();

    /* page fault：先尝试按需分配 */
    if (regs->int_no == 14 && cur) {
        if (handle_page_fault(cur, cr2, regs->err_code) == 0) {
            return;
        }
    }

    if (from_user) {
        if (!cur) {
            panic_regs(regs, "user exception without task");
        }

        int sig = signal_from_exception(regs->int_no);

        kprintf("[USER FAULT] pid=%d int=%d err=0x%x sig=%d cr2=0x%x eip=0x%x esp=0x%x uesp=0x%x ebp=0x%x cs=0x%x uss=0x%x eflags=0x%x\n",
                (int)cur->pid, (int)regs->int_no, regs->err_code, sig, cr2,
                regs->eip, regs->esp, regs->user_esp, regs->ebp,
                regs->cs, regs->user_ss, regs->eflags);

        struct sig_action *a = &cur->sig_actions[sig];
        if (a->handler == SIG_DFL || a->handler == SIG_IGN) {
            task_terminate(cur, 128 + sig);
            proc_unref(cur);
            schedule();
            return;
        }
        cur->pending_signals |= (1u << sig);
        signal_deliver_pending(regs, cur);
        return;
    }

    /* 内核态异常：page fault 先查异常表 */
    if (regs->int_no == 14) {
        uint32_t fixup = extable_lookup(regs->eip);
        if (fixup) {
            regs->eip = fixup;
            return;
        }
    }

    panic_regs(regs, "kernel exception int=%d err=%p",
               (int)regs->int_no, regs->err_code);
}

/* 硬件中断处理 */
void irq_handler(struct registers *regs) {
    /* EOI 先发——让 PIC 可以接受新中断。
     * 从 PIC 的 IRQ（>= 40）额外发从 PIC EOI。 */
    if (regs->int_no >= 40) {
        __asm__ volatile("mov $0x20, %%al; out %%al, $0xA0" ::: "eax", "memory");
    }
    __asm__ volatile("mov $0x20, %%al; out %%al, $0x20" ::: "eax", "memory");

    if (regs->int_no == 32) {
        /* IRQ 0（PIT）：调度器心跳。保留硬编码——
         * 它必须在 irq_handler 里直接处理，不能走注册表。 */
        proc_reap_graveyard();
        sleep_tick();

        struct task *current = get_current_task();
        if (current) {
            if (current->state == TASK_STATE_RUNNING)
                current->cpu_ticks++;
            current->time_slice--;
            if (current->time_slice == 0) {
                schedule();
            }
        } else {
            schedule();
        }
    } else if (regs->int_no >= 33 && regs->int_no <= 47) {
        /* IRQ 1..15：分发到注册表 */
        /* 中断到达时刻的 TSC 抖动（键盘/鼠标/网络事件时序）汇入熵池。 */
        {
            uint32_t lo, hi;
            __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
            random_mix((((uint64_t)hi << 32) | lo) ^ (uint64_t)regs->int_no);
        }
        irq_dispatch((uint8_t)(regs->int_no - 32));
    }

    struct task *cur = get_current_task();
    if (cur) {
        signal_deliver_pending(regs, cur);
    }
}

/* 系统调用处理入口 */
void isr_syscall_handler(struct registers *regs) {
    syscall_handler(regs);
}