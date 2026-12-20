#include <kthread.h>
#include <memory_layout.h>
#include <pmm.h>
#include <vmm.h>
#include <proc.h>
#include <printf.h>
#include <string.h>
#include <stddef.h>
#include <errno.h>
#include <scheduler.h>

extern uint32_t page_directory[1024];
extern void kthread_trampoline(void);

/*
 * kernel thread 初始栈帧（与 start.asm switch_to 对应）：
 *
 *   switch_to 会 pop edi/esi/ebx/ebp，然后 ret。
 *   因此 kernel_esp 指向：
 *     edi=0, esi=0, ebx=0, ebp=0, return=kthread_trampoline
 */
struct task *kthread_create(const char *name,
                            void (*fn)(void *),
                            void *arg) {
    if (!fn) return NULL;

    uint32_t task_phys = pmm_alloc_page();
    if (!task_phys) return NULL;

    uint32_t ks_phys = pmm_alloc_pages(KERNEL_STACK_PAGES);
    if (!ks_phys) {
        pmm_free_page(task_phys);
        return NULL;
    }

    uint32_t pid = task_alloc_pid();
    if (!pid) {
        pmm_free_pages(ks_phys, KERNEL_STACK_PAGES);
        pmm_free_page(task_phys);
        return NULL;
    }

    struct task *t = (struct task*)PHYS_TO_VIRT(task_phys);
    memset(t, 0, PAGE_SIZE);

    t->pid = pid;
    t->state = TASK_STATE_READY;
    t->time_slice = TIME_SLICE_TICKS;
    t->pgd = page_directory;
    t->kernel_stack_phys = ks_phys;
    t->user_stack_virt = 0;
    t->entry_point = (uint32_t)fn;

    t->flags = TASK_FLAG_KTHREAD;
    t->kthread_fn = fn;
    t->kthread_arg = arg;
    t->wait_chan = NULL;

    t->class = CLASS_KERNEL;
    t->caps = 0;
    t->uid = 0; t->gid = 0;
    t->euid = 0; t->egid = 0;
    t->ngroups = 1;
    t->groups[0] = 0;

    t->tgid = pid;
    t->tid = pid;
    t->is_thread = 0;
    t->refcount = 1;
    t->zombie = 0;
    t->creator_pid = 0;
    t->session_id = 0;

    t->stdin_slot.fd = -1;
    t->stdout_slot.fd = -1;
    t->stderr_slot.fd = -1;

    if (name && name[0]) {
        strncpy(t->image, name, sizeof(t->image) - 1);
        t->image[sizeof(t->image) - 1] = '\0';
    } else {
        strncpy(t->image, "kthread", sizeof(t->image) - 1);
        t->image[sizeof(t->image) - 1] = '\0';
    }
    t->cwd_volume[0] = '\0';
    t->cwd_path[0] = '/';
    t->cwd_path[1] = '\0';

    uint32_t *sp = (uint32_t*)((uint8_t*)PHYS_TO_VIRT(ks_phys)
                               + KERNEL_STACK_SIZE);
    *(--sp) = (uint32_t)kthread_trampoline;  /* ret target */
    *(--sp) = 0;                             /* ebp */
    *(--sp) = 0;                             /* ebx */
    *(--sp) = 0;                             /* esi */
    *(--sp) = 0;                             /* edi */
    t->kernel_esp = (uint32_t)sp;

    proc_register(t);
    enqueue_task(&ready_queue_head, &ready_queue_tail, t);

    kprintf("[KTHREAD] created %s pid=%d\n", t->image, (int)t->pid);
    return t;
}

/* 由 start.asm 的 kthread_trampoline 调用（Ring 0，当前任务已是 kthread）。 */
void kthread_entry(void) {
    /* kernel thread 首次进入时运行在调度器保存的 cli 上下文中，
     * 必须主动开中断，后台 I/O/写回线程才能被时钟正常调度。 */
    __asm__ volatile("sti" ::: "memory");
    struct task *t = get_current_task();
    if (t && (t->flags & TASK_FLAG_KTHREAD) && t->kthread_fn) {
        t->kthread_fn(t->kthread_arg);
    }
    kthread_exit();
}

void kthread_exit(void) {
    struct task *t = get_current_task();
    if (t) {
        task_terminate(t, 0);
        proc_unref(t);
    }
    schedule();
    for (;;) {
        __asm__ volatile("cli; hlt");
    }
}

void kthread_yield(void) {
    schedule();
}

void kthread_sleep_ms(uint32_t ms) {
    struct task *cur = get_current_task();
    if (!cur || ms == 0) return;

    cur->sleep_ticks = ms;
    block_current(TASK_STATE_SLEEPING);
    schedule();
}

void wait_queue_sleep(void *chan, uint32_t state) {
    struct task *cur = get_current_task();
    if (!cur) return;

    uint32_t flags = irq_save_flags();
    cur->wait_chan = chan;
    block_current(state);
    irq_restore_flags(flags);

    schedule();
    cur->wait_chan = NULL;
}

void wait_queue_wake(void *chan) {
    if (!chan) return;

    uint32_t flags = irq_save_flags();
    struct task *t = blocked_list_head;
    while (t) {
        struct task *next = t->next;
        if (t->wait_chan == chan) {
            t->wait_chan = NULL;
            unblock_task(t, TASK_STATE_READY);
        }
        t = next;
    }
    irq_restore_flags(flags);
}
