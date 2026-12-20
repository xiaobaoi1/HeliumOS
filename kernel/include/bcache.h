#ifndef BCACHE_H
#define BCACHE_H

#include <stdint.h>

struct blockdev;

void bcache_init(void);
void bcache_start(void);

int  bcache_read(struct blockdev *bd, uint32_t lba, uint8_t *out);
int  bcache_write(struct blockdev *bd, uint32_t lba, const uint8_t *in);

int  bcache_flush_device(struct blockdev *bd);
int  bcache_flush_all(void);
void bcache_drop_device(struct blockdev *bd);

/* 后台写回线程调用：把当前 dirty 扇区写回。 */
void bcache_writeback(void);

#endif
