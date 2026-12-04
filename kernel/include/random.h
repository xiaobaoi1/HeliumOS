#ifndef RANDOM_H
#define RANDOM_H

#include <stdint.h>

/* 内核 CSPRNG：
 *   - 启动时用 RDRAND（若 CPU 支持）、TSC、RTC、栈地址初始化 ChaCha20 DRBG；
 *   - 中断处理中持续向熵池混入 TSC 抖动；
 *   - random_bytes() 输出伪随机字节，供 SYS_GETRANDOM 使用。
 */
void random_init(void);

/* 向熵池混入一个 64 位样本（可在中断上下文调用，开销极小）。 */
void random_mix(uint64_t sample);

/* 填充 out（最多 n 字节）。返回 0 表示成功。 */
int random_bytes(void *out, uint32_t n);

#endif
