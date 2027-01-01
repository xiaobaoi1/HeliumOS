#include "syscall.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "errno.h"
#include "login_proto.h"
#include "auth_proto.h"
#include <stdint.h>
#include <stddef.h>

/*
 * LOGON —— 登录界面
 *
 * 本程序以 nobody 运行，不接触账户数据库：只负责收集用户名/密码，
 * 通过 init 继承下来的匿名管道交给 AUTH 认证服务；认证成功后 AUTH
 * 已把内核登录令牌授予本进程，本进程再转交给 init，由 init 创建
 * 桌面会话（凭证从令牌派生）。
 */

#define USERNAME_MAX 31
#define PASSWORD_MIN 8
#define PASSWORD_MAX 64

static void wipe(void *ptr, uint32_t size) {
    volatile uint8_t *p = (volatile uint8_t*)ptr;
    while (size--) *p++ = 0;
}

static int write_all_fd(int fd, const void *data, uint32_t size) {
    const uint8_t *p = (const uint8_t*)data;
    while (size) {
        int n = sys_write(fd, p, size);
        if (n <= 0) return -1;
        p += n;
        size -= (uint32_t)n;
    }
    return 0;
}

static int write_text(const char *text) {
    return write_all_fd(STDOUT_FILENO, text, (uint32_t)strlen(text));
}

static int read_line(const char *prompt, char *out, uint32_t capacity,
                     int mask) {
    uint32_t len = 0;
    int overflow = 0;
    if (write_text(prompt) < 0) return -1;
    for (;;) {
        char ch;
        int n = sys_read(STDIN_FILENO, &ch, 1);
        if (n != 1) return -1;
        if (ch == '\r' || ch == '\n') {
            write_text("\r\n");
            if (overflow) {
                wipe(out, capacity);
                return -2;
            }
            out[len] = '\0';
            return (int)len;
        }
        if (overflow) continue;
        /* 方向键/Home/End 等以 ESC 序列到达。登录输入框不做光标移动，
         * 直接消费掉整个序列，避免把 "[A" 之类写进用户名/密码。 */
        if ((unsigned char)ch == 0x1b) {
            char x;
            for (int i = 0; i < 3; i++) {
                if (sys_read(STDIN_FILENO, &x, 1) != 1) break;
                if (i == 0 && x != '[' && x != 'O') break;
                if (i >= 1 && ((x >= 'A' && x <= 'Z') || x == '~')) break;
            }
            continue;
        }
        if (ch == '\b' || (unsigned char)ch == 0x7f) {
            if (len) {
                len--;
                out[len] = '\0';
                write_text("\b \b");
            }
            continue;
        }
        if ((unsigned char)ch < 0x20 || (unsigned char)ch > 0x7e ||
            len + 1 >= capacity) {
            if (len + 1 >= capacity) overflow = 1;
            continue;
        }
        out[len++] = ch;
        out[len] = '\0';
        char echo = mask ? '*' : ch;
        write_all_fd(STDOUT_FILENO, &echo, 1);
    }
}

static int valid_username(const char *name, uint32_t len) {
    if (len == 0 || len > USERNAME_MAX) return 0;
    for (uint32_t i = 0; i < len; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'))
            return 0;
    }
    return 1;
}

/* ---------- 与 AUTH 服务的 RPC ---------- */

static int auth_rpc(uint32_t type, const char *username, const char *password,
                    struct auth_reply *rep) {
    struct auth_request req;
    memset(&req, 0, sizeof(req));
    req.magic = AUTH_REQ_MAGIC;
    req.type = type;
    req.pid = (uint32_t)proc_getpid();
    if (username) {
        uint32_t n = (uint32_t)strlen(username);
        if (n > AUTH_NAME_MAX) n = AUTH_NAME_MAX;
        memcpy(req.username, username, n);
    }
    if (password) {
        uint32_t n = (uint32_t)strlen(password);
        if (n > AUTH_PASS_MAX) n = AUTH_PASS_MAX;
        memcpy(req.password, password, n);
    }

    int w = pipe_write(AUTH_LOGON_REQ_HANDLE, &req, sizeof(req));
    wipe(&req, sizeof(req));
    if (w != (int)sizeof(req)) return -1;

    memset(rep, 0, sizeof(*rep));
    int r = pipe_read(AUTH_LOGON_REP_HANDLE, rep, sizeof(*rep));
    if (r != (int)sizeof(*rep)) return -1;
    if (rep->magic != AUTH_REP_MAGIC) return -1;
    return 0;
}

/* 指数退避：0.5s, 1s, 2s, 4s, 8s, 16s（封顶） */
static uint32_t backoff_ms(uint32_t fails) {
    uint32_t shift = fails ? fails - 1 : 0;
    if (shift > 5) shift = 5;
    return 500u << shift;
}

static int setup_account(void) {
    char username[USERNAME_MAX + 1] = {0};
    char password[PASSWORD_MAX + 1] = {0};
    char confirm[PASSWORD_MAX + 1] = {0};

    for (;;) {
        int len = read_line("New username (letters, digits, . _ -): ",
                            username, sizeof(username), 0);
        if (len == -2) {
            write_text("Username is too long.\r\n");
            continue;
        }
        if (len < 0) goto failed;
        if (valid_username(username, (uint32_t)len)) break;
        write_text("Username must be 1-31 valid characters.\r\n");
    }
    for (;;) {
        int len = read_line("New password (8-64 characters): ",
                            password, sizeof(password), 1);
        if (len == -2) {
            write_text("Password is too long.\r\n");
            continue;
        }
        if (len < 0) goto failed;
        if (len >= PASSWORD_MIN) break;
        write_text("Password must contain at least 8 characters.\r\n");
        wipe(password, sizeof(password));
    }
    int confirm_len = read_line("Confirm password: ", confirm,
                                sizeof(confirm), 1);
    if (confirm_len < 0) goto failed;
    if (confirm_len == -2) {
        write_text("Confirmation is too long; restart setup.\r\n");
        goto failed;
    }
    if (strcmp(password, confirm) != 0) {
        write_text("Passwords did not match; restart setup.\r\n");
        goto failed;
    }

    struct auth_reply rep;
    if (auth_rpc(AUTH_OP_CREATE, username, password, &rep) < 0) {
        write_text("Could not reach the authentication service.\r\n");
        goto failed;
    }
    wipe(password, sizeof(password));
    wipe(confirm, sizeof(confirm));

    if (rep.status == AUTH_ST_OK) {
        write_text("Account created. Sign in to continue.\r\n\r\n");
        wipe(username, sizeof(username));
        return 0;
    }
    if (rep.status == AUTH_ST_EXISTS)
        write_text("That username already exists.\r\n");
    else
        write_text("Could not create the account.\r\n");

failed:
    wipe(username, sizeof(username));
    wipe(password, sizeof(password));
    wipe(confirm, sizeof(confirm));
    return -1;
}

static int authenticate(unsigned int init_pid,
                        unsigned int *out_uid, unsigned int *out_gid,
                        int *out_token_handle,
                        char *out_username, unsigned int out_size) {
    char username[USERNAME_MAX + 1] = {0};
    char password[PASSWORD_MAX + 1] = {0};

    for (;;) {
        int name_len = read_line("Username: ", username, sizeof(username), 0);
        if (name_len == -2) {
            write_text("Login failed. Try again.\r\n\r\n");
            continue;
        }
        if (name_len < 0) goto failed;
        int pass_len = read_line("Password: ", password, sizeof(password), 1);
        if (pass_len == -2) {
            write_text("Login failed. Try again.\r\n\r\n");
            wipe(username, sizeof(username));
            sys_sleep_ms(backoff_ms(1));
            continue;
        }
        if (pass_len < 0) goto failed;

        struct auth_reply rep;
        if (auth_rpc(AUTH_OP_CHECK, username, password, &rep) < 0) {
            write_text("Could not reach the authentication service.\r\n");
            goto failed;
        }
        wipe(password, sizeof(password));

        if (rep.status == AUTH_ST_OK) {
            /* AUTH 已把令牌授予本进程；转交给 init，由桌面继承。 */
            int got = sys_token_grant(rep.token_handle, init_pid);
            sys_token_close(rep.token_handle);
            if (got < 0) {
                write_text("Could not hand the login token to init.\r\n");
                goto failed;
            }
            *out_uid = rep.uid;
            *out_gid = rep.gid;
            *out_token_handle = got;
            uint32_t n = (uint32_t)strlen(username);
            if (n >= out_size) n = out_size - 1;
            memcpy(out_username, username, n);
            out_username[n] = '\0';
            wipe(username, sizeof(username));
            return 0;
        }

        if (rep.status == AUTH_ST_LOCKED) {
            write_text("Too many failed sign-in attempts.\r\n");
            dprintf(STDOUT_FILENO,
                    "Account locked: %u second(s) remaining.\r\n\r\n",
                    rep.lock_seconds);
            if (rep.lock_seconds) {
                uint32_t ms = rep.lock_seconds * 1000u;
                if (ms > 3600000u) ms = 3600000u;
                sys_sleep_ms(ms);
            }
            wipe(username, sizeof(username));
            continue;
        }

        if (rep.status == AUTH_ST_DISABLED) {
            write_text("This account has been disabled by an administrator.\r\n");
            wipe(username, sizeof(username));
            sys_sleep_ms(backoff_ms(1));
            continue;
        }

        if (rep.status == AUTH_ST_ERROR) {
            write_text("Authentication service error; refusing login.\r\n");
            goto failed;
        }

        write_text("Login failed. Try again.\r\n");
        sys_sleep_ms(backoff_ms(rep.fail_count ? rep.fail_count : 1));
        wipe(username, sizeof(username));
    }

failed:
    wipe(username, sizeof(username));
    wipe(password, sizeof(password));
    return -1;
}

int main(int argc, char **argv) {
    int auth_fd = -1;
    unsigned int init_pid = 0;

    /* LOGON 由 TERM 启动时带 AUTH=1：stderr 是 init 继承下来的
     * 匿名管道写端，用于上报登录成功（帧协议见 login_proto.h）。 */
    for (int i = 1; i < argc; i++) {
        if (!argv[i]) continue;
        if (strcmp(argv[i], "AUTH=1") == 0) {
            auth_fd = STDERR_FILENO;
        } else if (strncmp(argv[i], "INITPID=", 8) == 0) {
            init_pid = (unsigned int)atoi(argv[i] + 8);
        }
    }
    if (init_pid == 0) {
        dprintf(2, "logon: missing INITPID; cannot deliver login token\n");
        return 1;
    }

    if (term_set_raw(1) < 0) {
        dprintf(2, "logon: must be launched in a terminal window\n");
        return 1;
    }

    write_text("\r\nHeliumOS account login\r\n"
               "-----------------------\r\n");

    struct auth_reply status;
    if (auth_rpc(AUTH_OP_STATUS, NULL, NULL, &status) < 0) {
        write_text("Authentication service is unavailable.\r\n");
        return 1;
    }
    if (status.status == AUTH_ST_ERROR) {
        write_text("Account database is invalid or corrupted; refusing login.\r\n");
        return 1;
    }
    if (status.status == AUTH_ST_EMPTY) {
        write_text("First boot: create the local account.\r\n\r\n");
        if (setup_account() < 0) return 1;
    }

    unsigned int uid = 0, gid = 0;
    int token_handle = -1;
    char username[32] = {0};
    if (authenticate(init_pid, &uid, &gid, &token_handle,
                     username, sizeof(username)) < 0)
        return 1;

    write_text("Login successful.\r\n");
    if (auth_fd >= 0) {
        struct login_success_message message;
        memset(&message, 0, sizeof(message));
        message.magic = LOGIN_SUCCESS_MAGIC;
        message.version = LOGIN_SUCCESS_VERSION;
        message.username_len = (uint32_t)strlen(username);
        message.uid = uid;
        message.gid = gid;
        message.token_handle = token_handle;
        memcpy(message.username, username, sizeof(message.username));
        if (write_all_fd(auth_fd, &message, sizeof(message)) < 0) {
            write_text("Could not notify the system about login.\r\n");
            return 1;
        }
    }
    term_set_raw(0);
    return 0;
}
