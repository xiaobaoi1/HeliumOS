#ifndef KTHREAD_H
#define KTHREAD_H

#include <task.h>

/* 创建一个内核线程（Ring 0、无用户地址空间、共享内核页目录）。 */
struct task *kthread_create(const char *name,
                            void (*fn)(void *),
                            void *arg);

/* 当前 kernel thread 退出；不会释放内核页目录。 */
void kthread_exit(void) __attribute__((noreturn));

/* 让出 CPU，回到调度器。 */
void kthread_yield(void);

/* 内核线程毫秒睡眠（由 PIT tick 唤醒）。 */
void kthread_sleep_ms(uint32_t ms);

/* 通用等待队列：chan 为任意对象地址（通常传 workqueue/key）。 */
void wait_queue_sleep(void *chan, uint32_t state);
void wait_queue_wake(void *chan);

/* 保存/恢复中断标志。单 CPU 的临界区使用。 */
static inline uint32_t irq_save_flags(void) {
    uint32_t flags;
    __asm__ volatile("pushfl; popl %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

static inline void irq_restore_flags(uint32_t flags) {
    __asm__ volatile("pushl %0; popfl" :: "r"(flags) : "memory", "cc");
}

#endif
