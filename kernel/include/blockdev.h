#ifndef BLOCKDEV_H
#define BLOCKDEV_H

#include <stdint.h>
#include <workqueue.h>

#define BLOCKDEV_MAX 8

#define BLOCK_OP_READ   1
#define BLOCK_OP_WRITE  2
#define BLOCK_OP_FLUSH  3

typedef int (*block_read_fn)(void *priv, uint32_t lba, uint32_t count,
                             uint8_t *buf);
typedef int (*block_write_fn)(void *priv, uint32_t lba, uint32_t count,
                              const uint8_t *buf);
typedef void (*block_flush_fn)(void *priv);

struct blockdev {
    uint32_t id;
    uint8_t  used;
    uint8_t  reserved[3];
    uint32_t sector_size;
    uint64_t sector_count;       /* 未知时为 0 */
    void *priv;
    block_read_fn  read;
    block_write_fn write;
    block_flush_fn flush;
    char name[24];
};

struct block_info {
    uint32_t id;
    uint32_t sector_size;
    uint64_t sector_count;
    char     name[24];
};

void blockdev_init(void);

/* 返回 >=0 的 blockdev id；失败返回负错误码。 */
int blockdev_register(const char *name, uint32_t sector_size,
                      uint64_t sector_count, void *priv,
                      block_read_fn read, block_write_fn write,
                      block_flush_fn flush);
int blockdev_unregister(uint32_t id, void *expected_priv);
struct blockdev *blockdev_get(uint32_t id);
struct blockdev *blockdev_get_by_priv(void *priv);
int blockdev_read(struct blockdev *bd, uint32_t lba, uint32_t count,
                  uint8_t *buf);
int blockdev_write(struct blockdev *bd, uint32_t lba, uint32_t count,
                   const uint8_t *buf);
void blockdev_flush(struct blockdev *bd);
/* 关机/重启前刷新所有已注册块设备。 */
void blockdev_flush_all(void);
int blockdev_list(struct blockdev **out, int max);

/* 异步块请求：submit 入队，wait 阻塞等待完成。 */
struct block_request {
    struct blockdev *bd;
    uint8_t  op;
    uint8_t  reserved[3];
    uint32_t lba;
    uint32_t count;
    void    *buf;
    int      status;
    volatile int done;
    struct work_item work;
};

int blockdev_submit(struct block_request *req);
int blockdev_wait(struct block_request *req);

#endif
