#include <token.h>
#include <task.h>
#include <string.h>

/* 全局令牌对象池。用户态看不到对象本身，只能通过句柄引用。 */
static struct login_token g_tokens[LOGIN_TOKEN_MAX];

struct login_token *token_create(uint16_t uid, uint16_t gid,
                                 const uint16_t *groups, uint8_t ngroups) {
    for (int i = 0; i < LOGIN_TOKEN_MAX; i++) {
        if (g_tokens[i].magic == 0) {
            struct login_token *tok = &g_tokens[i];
            memset(tok, 0, sizeof(*tok));
            tok->magic = LOGIN_TOKEN_MAGIC;
            tok->refcount = 1;
            tok->uid = uid;
            tok->gid = gid;
            if (ngroups > TOKEN_GROUPS_MAX) ngroups = TOKEN_GROUPS_MAX;
            tok->ngroups = ngroups;
            for (int j = 0; j < ngroups; j++)
                tok->groups[j] = groups ? groups[j] : 0;
            return tok;
        }
    }
    return NULL;
}

void token_ref(struct login_token *tok) {
    if (tok && tok->magic == LOGIN_TOKEN_MAGIC) tok->refcount++;
}

void token_unref(struct login_token *tok) {
    if (!tok || tok->magic != LOGIN_TOKEN_MAGIC) return;
    if (tok->refcount == 0) return;
    tok->refcount--;
    if (tok->refcount == 0) {
        /* 清空即归还池槽位；magic 归零表示空闲。 */
        memset(tok, 0, sizeof(*tok));
    }
}

int token_handle_install_at(struct task *t, int slot,
                            struct login_token *tok) {
    if (!t || !tok || tok->magic != LOGIN_TOKEN_MAGIC) return -1;
    if (slot < 0 || slot >= TOKEN_HANDLES_MAX) return -1;
    if (t->token_handles[slot].used) return -1;

    t->token_handles[slot].used = 1;
    t->token_handles[slot].token = tok;
    token_ref(tok);
    return slot;
}

int token_handle_install(struct task *t, struct login_token *tok) {
    if (!t) return -1;
    for (int i = 0; i < TOKEN_HANDLES_MAX; i++) {
        if (!t->token_handles[i].used)
            return token_handle_install_at(t, i, tok);
    }
    return -1;
}

struct login_token *token_handle_get(struct task *t, int h) {
    if (!t || h < 0 || h >= TOKEN_HANDLES_MAX) return NULL;
    if (!t->token_handles[h].used) return NULL;
    return t->token_handles[h].token;
}

int token_handle_close(struct task *t, int h) {
    if (!t || h < 0 || h >= TOKEN_HANDLES_MAX) return -1;
    if (!t->token_handles[h].used) return -1;

    struct login_token *tok = t->token_handles[h].token;
    t->token_handles[h].used = 0;
    t->token_handles[h].token = NULL;
    token_unref(tok);
    return 0;
}

void token_release_all(struct task *t) {
    if (!t) return;
    for (int i = 0; i < TOKEN_HANDLES_MAX; i++) {
        if (t->token_handles[i].used)
            token_handle_close(t, i);
    }
}
