#ifndef VOLMGR_H
#define VOLMGR_H

#include <blockdev.h>

/* 扫描新 blockdev 的分区并自动挂载 FAT32。初始启动已挂载的卷会跳过。 */
int volmgr_poll(void);

/* 设备移除前注销不再存在的卷。SYS 不会被热移除。 */
/* 返回 OK；SYS 卷拒绝卸载时返回 EBUSY。 */
int volmgr_remove_block(struct blockdev *bd);

#endif
