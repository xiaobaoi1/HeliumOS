#ifndef LOGIN_PROTO_H
#define LOGIN_PROTO_H

#include <stdint.h>

/*
 * 登录成功信号（LOGON -> init）
 *
 * 传输通道：init 创建的匿名内核管道。写端句柄通过 spawn 句柄继承
 * (SPAWN_PIPE_FROM_STDOUT) 传给 TERM，再由 TERM 传给 LOGON 的 stderr。
 * 管道没有名字，其他进程无法打开，因此无法伪造登录成功。
 *
 * 帧格式固定，init 在字节流中扫描 4 字节魔数以便跳过其它 stderr 噪声。
 */
#define LOGIN_SUCCESS_MAGIC   0x4C4F4755u   /* "LOGU" */
#define LOGIN_SUCCESS_VERSION 3u

struct login_success_message {
    uint32_t magic;
    uint32_t version;
    uint32_t username_len;
    uint32_t uid;
    uint32_t gid;
    /* LOGON 把令牌转交给 init 后，init 中该令牌的句柄槽位。 */
    int32_t  token_handle;
    char     username[32];
};

#endif
