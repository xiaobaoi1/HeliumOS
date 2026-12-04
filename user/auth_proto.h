#ifndef AUTH_PROTO_H
#define AUTH_PROTO_H

#include <stdint.h>

/*
 * LOGON <-> AUTH 认证协议
 *
 * 通道是 init 创建的两条匿名管道（请求 / 应答），句柄通过 spawn 的
 * 精确句柄继承传递。管道没有名字，其他进程无法打开，也无法伪造
 * 认证请求或应答。
 *
 *   LOGON  --(写 AUTH_LOGON_REQ_HANDLE)-->  AUTH
 *   LOGON  <--(读 AUTH_LOGON_REP_HANDLE)--  AUTH
 *
 * 认证成功后 AUTH 通过内核签发登录令牌，并把令牌句柄直接授予请求
 * 进程（LOGON），LOGON 再转交给 init；之后 DESKTOP 及其子进程从
 * 令牌派生 uid/gid。
 */

#define AUTH_REQ_MAGIC 0x45525541u   /* "AURE" */
#define AUTH_REP_MAGIC 0x50525541u   /* "AURP" */

/* 操作类型 */
#define AUTH_OP_STATUS 0   /* 查询账户库状态（是否首次启动） */
#define AUTH_OP_CHECK  1   /* 校验用户名/密码 */
#define AUTH_OP_CREATE 2   /* 创建账户（仅首次启动或 root 请求） */

/* 应答状态 */
#define AUTH_ST_OK     0
#define AUTH_ST_FAIL   1   /* 用户名或密码错误 */
#define AUTH_ST_EMPTY  2   /* 账户库为空（首次启动） */
#define AUTH_ST_LOCKED 3   /* 账户锁定中 */
#define AUTH_ST_EXISTS 4   /* 用户名已存在 */
#define AUTH_ST_ERROR  5   /* 账户库损坏 / 内部错误 / 无权限 */

#define AUTH_NAME_MAX 31
#define AUTH_PASS_MAX 64

struct auth_request {
    uint32_t magic;
    uint32_t type;
    uint32_t pid;                 /* 请求进程的 pid（AUTH 校验身份/授权） */
    char     username[AUTH_NAME_MAX + 1];
    char     password[AUTH_PASS_MAX + 1];
};

struct auth_reply {
    uint32_t magic;
    uint32_t status;
    uint16_t uid;
    uint16_t gid;
    uint32_t fail_count;
    uint32_t lock_seconds;        /* AUTH_ST_LOCKED 时剩余锁定秒数 */
    int32_t  token_handle;        /* 成功时：请求进程中的令牌句柄 */
};

/* AUTH 进程内的通道槽位 */
#define AUTH_REQ_HANDLE 0
#define AUTH_REP_HANDLE 1

/* TERM 把 init 传下来的认证通道转交给 LOGON 的固定槽位 */
#define AUTH_LOGON_REQ_HANDLE 4
#define AUTH_LOGON_REP_HANDLE 5

/* init -> TERM 的认证通道槽位 */
#define AUTH_TERM_REQ_HANDLE 5
#define AUTH_TERM_REP_HANDLE 6

/* 未登录进程使用的低权限 UID/GID（nobody） */
#define AUTH_NOBODY 65534

#endif
