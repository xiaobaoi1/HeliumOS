#include <devtree.h>
#include <ahci.h>
#include <ata.h>
#include <volmgr.h>
#include <errno.h>
#include <printf.h>
#include <string.h>

static struct devtree_node g_nodes[DEVTREE_MAX_NODES];
static struct devtree_event g_events[DEVTREE_EVENT_QUEUE];
static uint32_t g_event_head;
static uint32_t g_event_tail;
static uint32_t g_next_id = 1;

static void push_event(uint32_t type, struct devtree_node *node) {
    uint32_t next = (g_event_head + 1) % DEVTREE_EVENT_QUEUE;
    if (next == g_event_tail) {
        /* 队列满：丢最旧事件。 */
        g_event_tail = (g_event_tail + 1) % DEVTREE_EVENT_QUEUE;
    }
    struct devtree_event *e = &g_events[g_event_head];
    memset(e, 0, sizeof(*e));
    e->type = type;
    e->id = node ? node->id : 0;
    e->class_id = node ? node->class_id : 0;
    e->bus = node ? node->bus : 0;
    e->blockdev_id = (node && node->block) ? node->block->id : 0;
    if (node) strncpy(e->name, node->name, sizeof(e->name) - 1);
    g_event_head = next;
}

void devtree_init(void) {
    memset(g_nodes, 0, sizeof(g_nodes));
    memset(g_events, 0, sizeof(g_events));
    g_event_head = g_event_tail = 0;
    g_next_id = 1;
    kprintf("[DEVTREE] Initialized (%d nodes)\n", DEVTREE_MAX_NODES);
}

int devtree_add_block(struct blockdev *bd, uint8_t bus, uint32_t parent_id) {
    if (!bd) return EINVAL;
    for (int i = 0; i < DEVTREE_MAX_NODES; i++) {
        if (g_nodes[i].used) continue;
        struct devtree_node *n = &g_nodes[i];
        memset(n, 0, sizeof(*n));
        n->id = g_next_id++;
        n->used = 1;
        n->class_id = DEVTREE_CLASS_BLOCK;
        n->bus = bus;
        n->online = 1;
        n->parent_id = parent_id;
        n->block = bd;
        strncpy(n->name, bd->name, sizeof(n->name) - 1);
        push_event(DEVTREE_EVENT_ADD, n);
        kprintf("[DEVTREE] add %s id=%u bus=%u bd=%u\n",
                n->name, n->id, bus, bd->id);
        return (int)n->id;
    }
    return ENOSPC;
}

int devtree_remove_block(struct blockdev *bd) {
    if (!bd) return EINVAL;
    for (int i = 0; i < DEVTREE_MAX_NODES; i++) {
        struct devtree_node *n = &g_nodes[i];
        if (!n->used || n->block != bd) continue;
        push_event(DEVTREE_EVENT_REMOVE, n);
        kprintf("[DEVTREE] remove %s id=%u\n", n->name, n->id);
        memset(n, 0, sizeof(*n));
        return OK;
    }
    return ENOENT;
}

struct devtree_node *devtree_get(uint32_t id) {
    for (int i = 0; i < DEVTREE_MAX_NODES; i++)
        if (g_nodes[i].used && g_nodes[i].id == id)
            return &g_nodes[i];
    return NULL;
}

int devtree_list(struct devtree_node **out, int max) {
    int n = 0;
    if (!out) return 0;
    for (int i = 0; i < DEVTREE_MAX_NODES && n < max; i++)
        if (g_nodes[i].used) out[n++] = &g_nodes[i];
    return n;
}

int devtree_poll_event(struct devtree_event *out) {
    if (!out || g_event_head == g_event_tail) return -1;
    *out = g_events[g_event_tail];
    g_event_tail = (g_event_tail + 1) % DEVTREE_EVENT_QUEUE;
    return 0;
}

int devtree_poll(void) {
    if (!ahci_ready()) return 0;
    int changed = ahci_rescan();
    if (changed) {
        /* ATA 设备缓存需要跟随 AHCI 端口变化；新块设备再交给卷管理器。 */
        ata_rescan();
        volmgr_poll();
    }
    return changed;
}
