#ifndef SESSION_PROTO_H
#define SESSION_PROTO_H

#include <stdint.h>

/*
 * 会话控制协议（DESKTOP -> init）
 *
 * init 为每个会话创建一条匿名管道，只把写端通过 spawn 精确句柄继承
 * 交给该会话的 DESKTOP（固定槽位 SESSION_CTL_HANDLE）。管道没有名字，
 * 其他进程无法伪造“注销/锁屏/切换用户”请求。
 */

#define SESSION_CTL_MAGIC 0x53455343u   /* "SESC" */

#define SESSION_ACT_LOCK   1   /* 锁屏：保留会话与进程，重新认证后恢复 */
#define SESSION_ACT_LOGOUT 2   /* 注销：结束会话并清理其进程 */
#define SESSION_ACT_SWITCH 3   /* 切换用户：保留当前会话，前台切走 */

#define SESSION_CTL_HANDLE 6

struct session_ctl_request {
    uint32_t magic;
    uint32_t action;
};

/* 会话状态（init 内部记录） */
#define SESSION_STATE_ACTIVE       0   /* 前台活动会话 */
#define SESSION_STATE_LOCKED       1   /* 已登录但锁屏/后台，重新认证后恢复 */
#define SESSION_STATE_DISCONNECTED 2   /* 桌面已停止（会话记录保留） */

#define SESSION_MAX 4

#endif
