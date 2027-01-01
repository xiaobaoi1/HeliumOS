#ifndef AUTH_PROTO_H
#define AUTH_PROTO_H

#include <stdint.h>

/*
 * LOGON / SETTINGS <-> AUTH 认证与账户管理协议
 *
 * 通道是 init 创建的两条匿名管道（请求 / 应答），句柄通过 spawn 的
 * 精确句柄继承传递。管道没有名字，其他进程无法打开，也无法伪造
 * 认证请求或应答：
 *
 *   登录通道（LOGON）：
 *     LOGON  --(写 AUTH_LOGON_REQ_HANDLE)-->  AUTH
 *     LOGON  <--(读 AUTH_LOGON_REP_HANDLE)--  AUTH
 *
 *   账户管理通道（DESKTOP 继承，再转交 SETTINGS）：
 *     SETTINGS --(写 AUTH_ADMIN_SESSION_REQ_HANDLE)--> AUTH
 *     SETTINGS <--(读 AUTH_ADMIN_SESSION_REP_HANDLE)-- AUTH
 *
 * 认证/管理操作由 AUTH 依据请求中 pid 对应的内核 euid 与账户库判定
 * 权限：修改自己密码、查询自己信息不需要管理员；其余管理操作需要
 * 管理员（euid 0，或属于内置 admin 组的账户）。
 *
 * 登录成功后 AUTH 通过内核签发登录令牌，并把令牌句柄直接授予请求
 * 进程（LOGON），LOGON 再转交给 init；之后 DESKTOP 及其子进程从
 * 令牌派生 uid/gid/groups。
 */

#define AUTH_REQ_MAGIC 0x45525541u   /* "AURE" */
#define AUTH_REP_MAGIC 0x50525541u   /* "AURP" */

/* 操作类型 */
#define AUTH_OP_STATUS       0   /* 查询账户库状态（是否首次启动） */
#define AUTH_OP_CHECK        1   /* 校验用户名/密码并签发令牌 */
#define AUTH_OP_CREATE       2   /* 创建账户（首次启动或管理员） */
#define AUTH_OP_CHPASS       3   /* 修改自己的密码（需旧密码） */
#define AUTH_OP_RESET        4   /* 管理员重置指定账户密码（无需旧密码） */
#define AUTH_OP_DELETE       5   /* 管理员删除账户 */
#define AUTH_OP_DISABLE      6   /* 管理员禁用账户 */
#define AUTH_OP_ENABLE       7   /* 管理员重新启用账户 */
#define AUTH_OP_UNLOCK       8   /* 管理员解除登录失败锁定 */
#define AUTH_OP_LIST         9   /* 查询账户列表与分组列表 */
#define AUTH_OP_GROUP_CREATE 10  /* 管理员新建分组 */
#define AUTH_OP_GROUP_DELETE 11  /* 管理员删除分组 */
#define AUTH_OP_GROUP_ADD    12  /* 管理员把账户加入分组 */
#define AUTH_OP_GROUP_REMOVE 13  /* 管理员把账户移出分组 */

/* 应答状态 */
#define AUTH_ST_OK       0
#define AUTH_ST_FAIL     1   /* 用户名或密码错误 */
#define AUTH_ST_EMPTY    2   /* 账户库为空（首次启动） */
#define AUTH_ST_LOCKED   3   /* 账户锁定中 */
#define AUTH_ST_EXISTS   4   /* 用户名/分组名已存在 */
#define AUTH_ST_ERROR    5   /* 账户库损坏 / 内部错误 */
#define AUTH_ST_DENIED   6   /* 无权限 */
#define AUTH_ST_NOTFOUND 7   /* 账户/分组不存在 */
#define AUTH_ST_INVALID  8   /* 参数无效 / 密码策略不符 */
#define AUTH_ST_INUSE    9   /* 不能删除/禁用/降权自身或最后一个管理员 */
#define AUTH_ST_LIMIT    10  /* 账户或分组数量已达上限 */
#define AUTH_ST_WRONGPASS 11 /* 当前密码错误 */
#define AUTH_ST_DISABLED 12  /* 账户已禁用 */

#define AUTH_NAME_MAX       31
#define AUTH_PASS_MAX       64
#define AUTH_ACCOUNT_MAX    16
#define AUTH_GROUP_MAX      16
#define AUTH_GROUPS_MAX     8     /* 每账户最大附加组数（与内核 TASK_GROUPS_MAX 一致） */

/* 账户标志 */
#define AUTH_ACCOUNT_DISABLED 0x01

/* 内置管理员分组；成员（或 euid==0）可执行管理操作 */
#define AUTH_GID_ADMIN       1
#define AUTH_GID_FIRST       2000  /* 新建分组 GID 起始值 */
#define AUTH_GROUP_ADMIN_NAME "admin"

struct auth_request {
    uint32_t magic;
    uint32_t type;
    uint32_t pid;                 /* 请求进程的 pid（AUTH 校验身份/授权） */
    uint32_t arg;                 /* 预留 */
    char     username[AUTH_NAME_MAX + 1];      /* 目标账户 */
    char     password[AUTH_PASS_MAX + 1];      /* 旧密码 / 新密码（CREATE） */
    char     new_password[AUTH_PASS_MAX + 1];  /* 新密码（CHPASS / RESET） */
    char     group[AUTH_NAME_MAX + 1];         /* 分组名 */
};

struct auth_account_info {
    uint16_t uid;
    uint16_t gid;
    uint16_t flags;               /* AUTH_ACCOUNT_* */
    uint16_t ngroups;
    uint32_t fail_count;
    uint32_t lock_seconds;        /* 剩余锁定秒数；0 = 未锁定 */
    char     username[AUTH_NAME_MAX + 1];
    uint16_t groups[AUTH_GROUPS_MAX];  /* 附加组 GID */
};

struct auth_group_info {
    uint16_t gid;
    uint16_t member_count;
    char     name[AUTH_NAME_MAX + 1];
};

struct auth_reply {
    uint32_t magic;
    uint32_t status;
    uint16_t uid;
    uint16_t gid;
    uint32_t fail_count;
    uint32_t lock_seconds;        /* AUTH_ST_LOCKED 时剩余锁定秒数 */
    int32_t  token_handle;        /* 成功时：请求进程中的令牌句柄 */
    uint16_t flags;               /* 目标账户标志（QUERY/操作后） */
    uint16_t is_admin;            /* 请求者是否为管理员 */
    uint32_t count;               /* LIST：账户条目数 */
    uint32_t group_count;         /* LIST：分组条目数 */
    struct auth_account_info accounts[AUTH_ACCOUNT_MAX];
    struct auth_group_info   groups[AUTH_GROUP_MAX];
};

/* AUTH 进程内的通道槽位 */
#define AUTH_REQ_HANDLE        0   /* LOGON -> AUTH 请求 */
#define AUTH_REP_HANDLE        1   /* AUTH -> LOGON 应答 */
#define AUTH_ADMIN_REQ_HANDLE  2   /* SETTINGS -> AUTH 请求 */
#define AUTH_ADMIN_REP_HANDLE  3   /* AUTH -> SETTINGS 应答 */

/* TERM 把 init 传下来的认证通道转交给 LOGON 的固定槽位 */
#define AUTH_LOGON_REQ_HANDLE 4
#define AUTH_LOGON_REP_HANDLE 5

/* init -> TERM 的认证通道槽位 */
#define AUTH_TERM_REQ_HANDLE 5
#define AUTH_TERM_REP_HANDLE 6

/* init -> DESKTOP -> SETTINGS 的账户管理通道固定槽位（同一编号沿链继承） */
#define AUTH_ADMIN_SESSION_REQ_HANDLE 7
#define AUTH_ADMIN_SESSION_REP_HANDLE 8

/* 未登录进程使用的低权限 UID/GID（nobody） */
#define AUTH_NOBODY 65534

#endif
