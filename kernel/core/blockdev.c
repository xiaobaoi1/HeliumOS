#include <blockdev.h>
#include <kthread.h>
#include <task.h>
#include <scheduler.h>
#include <errno.h>
#include <printf.h>
#include <string.h>

static struct blockdev g_blockdevs[BLOCKDEV_MAX];
static uint32_t g_next_blockdev_id = 1;

void blockdev_init(void) {
    memset(g_blockdevs, 0, sizeof(g_blockdevs));
    g_next_blockdev_id = 1;
    kprintf("[BLOCK] Initialized (%d slots)\n", BLOCKDEV_MAX);
}

int blockdev_register(const char *name, uint32_t sector_size,
                      uint64_t sector_count, void *priv,
                      block_read_fn read, block_write_fn write,
                      block_flush_fn flush) {
    if (!name || !name[0] || !read) return EINVAL;
    if (sector_size == 0) sector_size = 512;

    for (int i = 0; i < BLOCKDEV_MAX; i++) {
        if (!g_blockdevs[i].used) {
            struct blockdev *bd = &g_blockdevs[i];
            memset(bd, 0, sizeof(*bd));
            bd->used = 1;
            bd->id = g_next_blockdev_id++;
            if (bd->id == 0) bd->id = g_next_blockdev_id++;
            bd->sector_size = sector_size;
            bd->sector_count = sector_count;
            bd->priv = priv;
            bd->read = read;
            bd->write = write;
            bd->flush = flush;
            strncpy(bd->name, name, sizeof(bd->name) - 1);
            kprintf("[BLOCK] Registered %s id=%u sectors=%u\n",
                    bd->name, bd->id, (unsigned int)sector_count);
            return (int)bd->id;
        }
    }
    return ENOSPC;
}

int blockdev_unregister(uint32_t id, void *expected_priv) {
    for (int i = 0; i < BLOCKDEV_MAX; i++) {
        struct blockdev *bd = &g_blockdevs[i];
        if (!bd->used || bd->id != id) continue;
        if (expected_priv && bd->priv != expected_priv) return EPERM;
        bd->used = 0;
        memset(bd, 0, sizeof(*bd));
        return OK;
    }
    return ENOENT;
}

struct blockdev *blockdev_get(uint32_t id) {
    for (int i = 0; i < BLOCKDEV_MAX; i++)
        if (g_blockdevs[i].used && g_blockdevs[i].id == id)
            return &g_blockdevs[i];
    return NULL;
}

struct blockdev *blockdev_get_by_priv(void *priv) {
    if (!priv) return NULL;
    for (int i = 0; i < BLOCKDEV_MAX; i++)
        if (g_blockdevs[i].used && g_blockdevs[i].priv == priv)
            return &g_blockdevs[i];
    return NULL;
}

int blockdev_read(struct blockdev *bd, uint32_t lba, uint32_t count,
                  uint8_t *buf) {
    if (!bd || !bd->used || !bd->read) return EINVAL;
    return bd->read(bd->priv, lba, count, buf);
}

int blockdev_write(struct blockdev *bd, uint32_t lba, uint32_t count,
                   const uint8_t *buf) {
    if (!bd || !bd->used || !bd->write) return EINVAL;
    return bd->write(bd->priv, lba, count, buf);
}

void blockdev_flush(struct blockdev *bd) {
    if (bd && bd->used && bd->flush) bd->flush(bd->priv);
}

void blockdev_flush_all(void) {
    for (int i = 0; i < BLOCKDEV_MAX; i++) {
        struct blockdev *bd = &g_blockdevs[i];
        if (bd->used && bd->flush) bd->flush(bd->priv);
    }
}

static void blockdev_work(void *arg) {
    struct block_request *req = (struct block_request*)arg;
    int status = -1;

    if (req && req->bd && req->bd->used) {
        switch (req->op) {
            case BLOCK_OP_READ:
                status = blockdev_read(req->bd, req->lba, req->count,
                                       (uint8_t*)req->buf);
                break;
            case BLOCK_OP_WRITE:
                status = blockdev_write(req->bd, req->lba, req->count,
                                        (const uint8_t*)req->buf);
                break;
            case BLOCK_OP_FLUSH:
                blockdev_flush(req->bd);
                status = 0;
                break;
            default:
                status = EINVAL;
                break;
        }
    }

    req->status = status;
    req->done = 1;
    wait_queue_wake(req);
}

int blockdev_submit(struct block_request *req) {
    if (!req || !req->bd || !req->bd->used) return EINVAL;
    req->status = 0;
    req->done = 0;
    req->work.fn = blockdev_work;
    req->work.arg = req;
    req->work.next = NULL;
    return workqueue_submit(workqueue_system(), &req->work);
}

int blockdev_wait(struct block_request *req) {
    if (!req) return EINVAL;

    for (;;) {
        uint32_t flags = irq_save_flags();
        if (req->done) {
            int status = req->status;
            irq_restore_flags(flags);
            return status;
        }

        struct task *cur = get_current_task();
        if (!cur) {
            irq_restore_flags(flags);
            return -1;
        }

        cur->wait_chan = req;
        block_current(TASK_STATE_WAITING_IO);
        irq_restore_flags(flags);

        schedule();
        cur->wait_chan = NULL;
    }
}

int blockdev_list(struct blockdev **out, int max) {
    int n = 0;
    if (!out) return 0;
    for (int i = 0; i < BLOCKDEV_MAX && n < max; i++)
        if (g_blockdevs[i].used) out[n++] = &g_blockdevs[i];
    return n;
}
