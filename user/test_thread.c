/* 内核线程组测试：在同一进程中创建两个共享地址空间的线程。 */
#include "syscall.h"
#include "stdio.h"

static volatile int g_done;
static char g_stack1[8192] __attribute__((aligned(16)));
static char g_stack2[8192] __attribute__((aligned(16)));

static void worker(void *arg) {
    sys_sleep_ms((int)(unsigned int)arg);
    __sync_fetch_and_add((int *)&g_done, 1);
    proc_exit(0);
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    g_done = 0;

    int t1 = thread_create(worker, g_stack1 + sizeof(g_stack1),
                           (void *)25000);
    int t2 = thread_create(worker, g_stack2 + sizeof(g_stack2),
                           (void *)30000);
    printf("thread test: tids %d %d (pid %d)\n", t1, t2, proc_getpid());
    if (t1 < 0 || t2 < 0) {
        printf("thread test: FAIL (create)\n");
        return 1;
    }

    for (int i = 0; i < 35; i++) {
        sys_sleep_ms(1000);
        if (g_done >= 2) break;
    }
    printf("thread test: %s (%d/2)\n", g_done >= 2 ? "PASS" : "FAIL", g_done);
    return g_done >= 2 ? 0 : 1;
}
