#include "syscall.h"

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    for (;;) {
        /* IDLE 是内核启动的 root 进程；用它做低频设备树轮询，
         * 避免在 PIT 中断上下文里执行 AHCI 端口热插拔扫描。 */
        sys_dev_poll();
        sys_sleep_ms(1000);
    }
    return 0;
}