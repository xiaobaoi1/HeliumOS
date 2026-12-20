#include <workqueue.h>
#include <kthread.h>
#include <task.h>
#include <scheduler.h>
#include <printf.h>
#include <errno.h>
#include <stddef.h>

static struct workqueue g_system_wq;
static struct task *g_kworker = NULL;

void workqueue_init(struct workqueue *wq) {
    if (!wq) return;
    wq->head = NULL;
    wq->tail = NULL;
}

int workqueue_submit(struct workqueue *wq, struct work_item *item) {
    if (!wq || !item || !item->fn) return EINVAL;
    item->next = NULL;

    uint32_t flags = irq_save_flags();
    if (wq->tail) {
        wq->tail->next = item;
    } else {
        wq->head = item;
    }
    wq->tail = item;
    wait_queue_wake(wq);
    irq_restore_flags(flags);
    return 0;
}

struct workqueue *workqueue_system(void) {
    return &g_system_wq;
}

static void kworker_main(void *arg) {
    struct workqueue *wq = (struct workqueue*)arg;
    kprintf("[KTHREAD] kworker running\n");

    for (;;) {
        uint32_t flags = irq_save_flags();
        struct work_item *item = wq->head;
        if (item) {
            wq->head = item->next;
            if (!wq->head) wq->tail = NULL;
            item->next = NULL;
            irq_restore_flags(flags);

            item->fn(item->arg);
            continue;
        }

        struct task *cur = get_current_task();
        if (cur) {
            cur->wait_chan = wq;
            block_current(TASK_STATE_WAITING_WORK);
            irq_restore_flags(flags);
            schedule();
            cur->wait_chan = NULL;
        } else {
            irq_restore_flags(flags);
            schedule();
        }
    }
}

void workqueue_start(void) {
    workqueue_init(&g_system_wq);
    g_kworker = kthread_create("kworker", kworker_main, &g_system_wq);
    if (!g_kworker) {
        kprintf("[KTHREAD] failed to create kworker\n");
    }
}
