#include <bcache.h>
#include <blockdev.h>
#include <kthread.h>
#include <task.h>
#include <scheduler.h>
#include <pmm.h>
#include <memory_layout.h>
#include <printf.h>
#include <string.h>
#include <errno.h>
#include <stddef.h>

#define BCACHE_MAX       8192
#define BCACHE_SECTOR    512u

struct bcache_entry {
    struct blockdev *bd;
    uint32_t lba;
    uint8_t *data;
    uint8_t  valid;
    uint8_t  dirty;
    uint8_t  busy;
    uint8_t  reserved;
    uint32_t lru;
};

static struct bcache_entry g_cache[BCACHE_MAX];
static uint32_t g_lru_clock = 0;

static inline void lru_touch(struct bcache_entry *e) {
    e->lru = ++g_lru_clock;
}

static struct bcache_entry *find_entry_locked(struct blockdev *bd,
                                              uint32_t lba) {
    for (int i = 0; i < BCACHE_MAX; i++) {
        struct bcache_entry *e = &g_cache[i];
        if (e->bd == bd && e->lba == lba) return e;
    }
    return NULL;
}

static int ensure_data_locked(struct bcache_entry *e) {
    if (e->data) return 0;
    uint32_t phys = pmm_alloc_page();
    if (!phys) return ENOMEM;
    e->data = (uint8_t*)PHYS_TO_VIRT(phys);
    return 0;
}

static struct bcache_entry *alloc_entry_locked(struct blockdev *bd,
                                               uint32_t lba) {
    struct bcache_entry *victim = NULL;

    for (int i = 0; i < BCACHE_MAX; i++) {
        struct bcache_entry *e = &g_cache[i];
        if (!e->bd) {
            victim = e;
            goto found;
        }
        if (e->valid && !e->dirty && !e->busy) {
            if (!victim || e->lru < victim->lru) victim = e;
        }
    }

    if (!victim) return NULL;

    victim->valid = 0;
    victim->dirty = 0;
    victim->busy = 0;
    victim->lba = 0;

found:
    if (ensure_data_locked(victim) < 0) return NULL;
    victim->bd = bd;
    victim->lba = lba;
    victim->valid = 0;
    victim->dirty = 0;
    victim->busy = 0;
    lru_touch(victim);
    return victim;
}

static void wait_entry_locked(struct bcache_entry *e) {
    struct task *cur = get_current_task();
    if (!cur) return;
    cur->wait_chan = e;
    block_current(TASK_STATE_WAITING_IO);
}

static int bcache_do_read(struct blockdev *bd, uint32_t lba,
                          struct bcache_entry *e) {
    struct block_request req;
    memset(&req, 0, sizeof(req));
    req.bd = bd;
    req.op = BLOCK_OP_READ;
    req.lba = lba;
    req.count = 1;
    req.buf = e->data;

    if (!get_current_task()) {
        return blockdev_read(bd, lba, 1, e->data);
    }

    int r = blockdev_submit(&req);
    if (r < 0) return r;
    return blockdev_wait(&req);
}

static int bcache_do_write(struct blockdev *bd, uint32_t lba,
                           struct bcache_entry *e) {
    struct block_request req;
    memset(&req, 0, sizeof(req));
    req.bd = bd;
    req.op = BLOCK_OP_WRITE;
    req.lba = lba;
    req.count = 1;
    req.buf = e->data;

    if (!get_current_task()) {
        return blockdev_write(bd, lba, 1, e->data);
    }

    int r = blockdev_submit(&req);
    if (r < 0) return r;
    return blockdev_wait(&req);
}

int bcache_read(struct blockdev *bd, uint32_t lba, uint8_t *out) {
    if (!bd || !out) return EINVAL;

    for (;;) {
        uint32_t flags = irq_save_flags();
        struct bcache_entry *e = find_entry_locked(bd, lba);

        if (e) {
            if (e->valid) {
                memcpy(out, e->data, BCACHE_SECTOR);
                lru_touch(e);
                irq_restore_flags(flags);
                return 0;
            }
            if (e->busy) {
                if (!get_current_task()) {
                    irq_restore_flags(flags);
                    return EBUSY;
                }
                wait_entry_locked(e);
                irq_restore_flags(flags);
                schedule();
                struct task *cur = get_current_task();
                if (cur) cur->wait_chan = NULL;
                continue;
            }
            e->busy = 1;
        } else {
            e = alloc_entry_locked(bd, lba);
            if (!e) {
                irq_restore_flags(flags);
                return ENOSPC;
            }
            e->busy = 1;
        }

        e->valid = 0;
        e->dirty = 0;
        irq_restore_flags(flags);

        int status = bcache_do_read(bd, lba, e);

        flags = irq_save_flags();
        if (status == 0) {
            e->valid = 1;
            memcpy(out, e->data, BCACHE_SECTOR);
            lru_touch(e);
        } else {
            e->bd = NULL;
            e->lba = 0;
        }
        e->busy = 0;
        irq_restore_flags(flags);
        wait_queue_wake(e);
        return status;
    }
}

int bcache_write(struct blockdev *bd, uint32_t lba, const uint8_t *in) {
    if (!bd || !in) return EINVAL;

    for (;;) {
        uint32_t flags = irq_save_flags();
        struct bcache_entry *e = find_entry_locked(bd, lba);
        if (!e) {
            e = alloc_entry_locked(bd, lba);
            if (!e) {
                irq_restore_flags(flags);
                return ENOSPC;
            }
        }

        if (e->busy) {
            if (!get_current_task()) {
                irq_restore_flags(flags);
                return EBUSY;
            }
            wait_entry_locked(e);
            irq_restore_flags(flags);
            schedule();
            struct task *cur = get_current_task();
            if (cur) cur->wait_chan = NULL;
            continue;
        }

        memcpy(e->data, in, BCACHE_SECTOR);
        e->valid = 1;
        e->dirty = 1;
        lru_touch(e);
        irq_restore_flags(flags);
        return 0;
    }
}

static int flush_entry(struct bcache_entry *e) {
    if (!e) return 0;

    uint32_t flags = irq_save_flags();
    if (!e->bd || !e->dirty || e->busy) {
        irq_restore_flags(flags);
        return 0;
    }

    struct blockdev *bd = e->bd;
    uint32_t lba = e->lba;
    e->busy = 1;
    irq_restore_flags(flags);

    int status = bcache_do_write(bd, lba, e);

    flags = irq_save_flags();
    if (status == 0) e->dirty = 0;
    e->busy = 0;
    irq_restore_flags(flags);
    wait_queue_wake(e);
    return status;
}

int bcache_flush_device(struct blockdev *bd) {
    if (!bd) return 0;
    int result = 0;

    for (int i = 0; i < BCACHE_MAX; i++) {
        uint32_t flags = irq_save_flags();
        struct bcache_entry *e = &g_cache[i];
        int match = (e->bd == bd && e->dirty);
        irq_restore_flags(flags);
        if (!match) continue;
        int r = flush_entry(e);
        if (r < 0 && result == 0) result = r;
    }
    return result;
}

int bcache_flush_all(void) {
    int result = 0;
    for (int i = 0; i < BCACHE_MAX; i++) {
        uint32_t flags = irq_save_flags();
        struct bcache_entry *e = &g_cache[i];
        int match = (e->bd && e->dirty);
        irq_restore_flags(flags);
        if (!match) continue;
        int r = flush_entry(e);
        if (r < 0 && result == 0) result = r;
    }
    return result;
}

void bcache_drop_device(struct blockdev *bd) {
    if (!bd) return;
    uint32_t flags = irq_save_flags();
    for (int i = 0; i < BCACHE_MAX; i++) {
        struct bcache_entry *e = &g_cache[i];
        if (e->bd == bd) {
            e->bd = NULL;
            e->lba = 0;
            e->valid = 0;
            e->dirty = 0;
            e->busy = 0;
        }
    }
    irq_restore_flags(flags);
}

void bcache_writeback(void) {
    (void)bcache_flush_all();
}

static void kflusher_main(void *arg) {
    (void)arg;
    kprintf("[KTHREAD] kflusher running\n");
    for (;;) {
        kthread_sleep_ms(1000);
        bcache_writeback();
    }
}

void bcache_init(void) {
    memset(g_cache, 0, sizeof(g_cache));
    g_lru_clock = 0;
}

void bcache_start(void) {
    if (!kthread_create("kflusher", kflusher_main, NULL))
        kprintf("[KTHREAD] failed to create kflusher\n");
}

