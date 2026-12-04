#ifndef TOKEN_H
#define TOKEN_H

#include <stdint.h>

/*
 * 登录令牌（内核对象）
 *
 * 认证服务校验密码成功后，由内核生成一个 login_token 对象，并把它的
 * 句柄授予该进程。令牌是不可伪造的内核对象：用户态只能拿到一个整数
 * 句柄，无法拼出新的令牌；句柄只能通过 SYS_TOKEN_GRANT 或 spawn 继承
 * 传递给其他进程。
 *
 * 进程创建时如果父进程持有令牌（token_handles[0]），子进程自动继承，
 * 其 uid/gid/附加组从令牌派生，而不是从父进程的 euid 复制。
 */

#define LOGIN_TOKEN_MAGIC 0x4E544B4Cu   /* "LTKN" */
#define LOGIN_TOKEN_MAX 64
/* 每个进程的令牌句柄上限。init 需要长期持有每个登录会话的令牌，
 * 因此留出比最大会话数更多的槽位（会话切换时还会短暂出现新令牌）。 */
#define TOKEN_HANDLES_MAX 8
#define TOKEN_GROUPS_MAX 8

struct task;

struct login_token {
    uint32_t magic;
    uint32_t refcount;
    uint16_t uid;
    uint16_t gid;
    uint16_t groups[TOKEN_GROUPS_MAX];
    uint8_t  ngroups;
    uint8_t  reserved[3];
};

/* 每进程持有的令牌句柄 */
struct token_handle {
    uint8_t             used;
    uint8_t             reserved[3];
    struct login_token *token;
};

/* ---------- 令牌对象 ---------- */
struct login_token *token_create(uint16_t uid, uint16_t gid,
                                 const uint16_t *groups, uint8_t ngroups);
void token_ref(struct login_token *tok);
void token_unref(struct login_token *tok);

/* ---------- 句柄 ---------- */
int  token_handle_install(struct task *t, struct login_token *tok);
int  token_handle_install_at(struct task *t, int slot,
                             struct login_token *tok);
struct login_token *token_handle_get(struct task *t, int h);
int  token_handle_close(struct task *t, int h);
void token_release_all(struct task *t);

#endif
