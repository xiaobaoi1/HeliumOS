#ifndef DEVTREE_H
#define DEVTREE_H

#include <stdint.h>
#include <blockdev.h>

#define DEVTREE_MAX_NODES 16
#define DEVTREE_EVENT_QUEUE 32

enum devtree_class {
    DEVTREE_CLASS_UNKNOWN = 0,
    DEVTREE_CLASS_BLOCK   = 1,
    DEVTREE_CLASS_NET     = 2,
    DEVTREE_CLASS_INPUT   = 3,
    DEVTREE_CLASS_DISPLAY = 4,
};

enum devtree_bus {
    DEVTREE_BUS_PLATFORM = 0,
    DEVTREE_BUS_PCI      = 1,
    DEVTREE_BUS_AHCI     = 2,
    DEVTREE_BUS_USB      = 3,
};

enum devtree_event_type {
    DEVTREE_EVENT_ADD    = 1,
    DEVTREE_EVENT_REMOVE = 2,
    DEVTREE_EVENT_CHANGE = 3,
};

struct devtree_event {
    uint32_t type;
    uint32_t id;
    uint32_t class_id;
    uint32_t bus;
    uint32_t blockdev_id;
    char name[24];
};

struct devtree_node {
    uint32_t id;
    uint8_t  used;
    uint8_t  class_id;
    uint8_t  bus;
    uint8_t  online;
    uint32_t parent_id;
    struct blockdev *block;
    char name[24];
};

void devtree_init(void);

/* 注册 blockdev 对应的设备节点；返回节点 id，失败返回负错误码。 */
int devtree_add_block(struct blockdev *bd, uint8_t bus, uint32_t parent_id);
int devtree_remove_block(struct blockdev *bd);
struct devtree_node *devtree_get(uint32_t id);
int devtree_list(struct devtree_node **out, int max);

/* 取一个设备事件；返回 0 成功，-1 表示队列为空。 */
int devtree_poll_event(struct devtree_event *out);

/* 驱动/总线周期扫描入口。当前由 IDLE 进程定期触发。 */
int devtree_poll(void);

#endif
