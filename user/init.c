#include "syscall.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "errno.h"
#include <stdint.h>
#include "wm_proto.h"
#include "shm_layout.h"
#include "signal.h"
#include "login_proto.h"
#include "auth_proto.h"
#include "session_proto.h"

/* 认证服务通道（init 保留全部端，以便 AUTH/LOGON 重启后继续复用） */
static int g_auth_req_wr = -1;   /* LOGON -> AUTH 写端 */
static int g_auth_rep_rd = -1;   /* AUTH -> LOGON 读端 */
static int g_auth_admin_req_wr = -1;  /* SETTINGS -> AUTH 写端（继承给 DESKTOP） */
static int g_auth_admin_rep_rd = -1;  /* AUTH -> SETTINGS 读端（继承给 DESKTOP） */

static int spawn_login_window(unsigned int screen_w, unsigned int screen_h,
                              unsigned int generation, int *success_fd,
                              char *shm_out, unsigned int shm_out_size,
                              char *ev_out, unsigned int ev_out_size) {
    char shm_name[16], ev_name[16], width[8], height[8];
    snprintf(shm_name, sizeof(shm_name), "lg-%x-%x",
             (unsigned int)proc_getpid() & 0xFFFF, generation & 0xFFFF);
    snprintf(ev_name, sizeof(ev_name), "le-%x-%x",
             (unsigned int)proc_getpid() & 0xFFFF, generation & 0xFFFF);
    snprintf(shm_out, shm_out_size, "%s", shm_name);
    snprintf(ev_out, ev_out_size, "%s", ev_name);

    int shm_size = (int)shm_total_size((int)screen_w, (int)screen_h);
    int shm_id = sys_shm_open(shm_name, (unsigned int)shm_size, 0);
    if (shm_id < 0) return shm_id;

    pipe_unlink(ev_name);
    int ev_fds[2];
    if (pipe_named(ev_name, ev_fds) < 0) {
        sys_shm_unlink(shm_name);
        return -1;
    }
    pipe_close(ev_fds[0]);
    pipe_close(ev_fds[1]);

    /* 登录成功信号走匿名管道（内核 pipe 对象）。
     * init 保留读端，写端通过 spawn_params.out_pipe 继承给 TERM，
     * 再由 TERM 以句柄继承方式交给 LOGON 的 stderr。
     * 管道没有名字，其他进程无法按名字打开，因此无法伪造登录。 */
    int success_fds[2];
    if (pipe_create(success_fds) < 0) {
        sys_shm_unlink(shm_name);
        pipe_unlink(ev_name);
        return -1;
    }
    *success_fd = success_fds[0];
    int success_wr = success_fds[1];

    snprintf(width, sizeof(width), "%u", screen_w);
    snprintf(height, sizeof(height), "%u", screen_h);
    char *term_argv[] = {
        "TERM", shm_name, width, height, ev_name,
        "SYS:/SYSTEM/BIN/LOGON",
        "AUTH=1", NULL
    };
    struct spawn_params sp;
    memset(&sp, 0, sizeof(sp));
    sp.size = sizeof(sp);
    sp.in_fd = sp.out_fd = sp.err_fd = SPAWN_FD_INHERIT;
    sp.in_pipe = sp.out_pipe = sp.err_pipe = -1;
    sp.in_pty = sp.out_pty = sp.err_pty = -1;
    /* 登录终端以 nobody 运行：绝不继承 init 的会话令牌（句柄或凭证）。 */
    sp.spawn_token = -1;
    sp.child_uid = AUTH_NOBODY;
    sp.child_gid = AUTH_NOBODY;
    /* 把匿名管道写端句柄传给 TERM（占用其 stdout slot）。 */
    sp.out_pipe = success_wr;
    sp.child_class = CLASS_USER;
    /* 认证通道：固定槽位继承给 TERM，再由 TERM 转交 LOGON。 */
    sp.inherit_count = 2;
    sp.inherit_from[0] = g_auth_req_wr;
    sp.inherit_to[0]   = AUTH_TERM_REQ_HANDLE;
    sp.inherit_from[1] = g_auth_rep_rd;
    sp.inherit_to[1]   = AUTH_TERM_REP_HANDLE;
    int h = proc_spawn("SYS:/SYSTEM/BIN/TERM", term_argv, &sp);
    /* 句柄已复制进子进程，init 关闭自己的写端引用。 */
    pipe_close(success_wr);
    if (h < 0) {
        pipe_close(*success_fd);
        *success_fd = -1;
        sys_shm_unlink(shm_name);
        pipe_unlink(ev_name);
        return h;
    }

    /* WM 的 inbox 由 WM 进程启动后才创建，这里给它最多 2 秒时间，
     * 避免因启动顺序竞争把刚拉起的登录终端杀掉重来。 */
    int inbox = -1;
    for (int attempt = 0; attempt < 40; attempt++) {
        inbox = pipe_open(WM_INBOX_NAME, 1);
        if (inbox >= 0) break;
        sys_sleep_ms(50);
    }
    if (inbox < 0) {
        int ph = proc_open(sp.out_pid, PROC_TERMINATE);
        if (ph >= 0) {
            proc_kill(ph, SIGTERM);
            proc_close(ph);
        }
        proc_close(h);
        pipe_close(*success_fd);
        *success_fd = -1;
        sys_shm_unlink(shm_name);
        pipe_unlink(ev_name);
        return inbox;
    }

    struct wm_request request;
    memset(&request, 0, sizeof(request));
    request.magic = WM_MAGIC;
    request.type = WM_REQ_CREATE;
    request.kind = WM_KIND_LOGIN;
    request.w = screen_w;
    request.h = screen_h;
    request.x = 0;
    request.y = 0;
    request.owner_pid = sp.out_pid ? sp.out_pid : (unsigned int)proc_getpid();
    strncpy(request.shm_name, shm_name, sizeof(request.shm_name) - 1);
    strncpy(request.ev_name, ev_name, sizeof(request.ev_name) - 1);
    strncpy(request.title, "HeliumOS Login", sizeof(request.title) - 1);
    if (pipe_write(inbox, &request, sizeof(request)) != sizeof(request)) {
        int ph = proc_open(sp.out_pid, PROC_TERMINATE);
        if (ph >= 0) {
            proc_kill(ph, SIGTERM);
            proc_close(ph);
        }
        proc_close(h);
        pipe_close(inbox);
        pipe_close(*success_fd);
        *success_fd = -1;
        sys_shm_unlink(shm_name);
        pipe_unlink(ev_name);
        return -1;
    }
    pipe_close(inbox);
    return h;
}

static void cleanup_login_pipe(int *success_fd) {
    if (*success_fd >= 0) pipe_close(*success_fd);
    *success_fd = -1;
}

/* 系统服务：系统会话、root 凭证、不继承任何登录令牌。 */
static int spawn_system_service(const char *path, char *const argv[],
                                char *const envp[], uint32_t child_class,
                                uint32_t child_caps) {
    struct spawn_params sp;
    memset(&sp, 0, sizeof(sp));
    sp.size = sizeof(sp);
    sp.in_fd = sp.out_fd = sp.err_fd = SPAWN_FD_INHERIT;
    sp.in_pipe = sp.out_pipe = sp.err_pipe = -1;
    sp.in_pty = sp.out_pty = sp.err_pty = -1;
    sp.envp = (uint32_t)envp;
    sp.child_class = child_class;
    sp.child_caps = child_caps;
    sp.child_uid = SPAWN_CRED_INHERIT;
    sp.child_gid = SPAWN_CRED_INHERIT;
    sp.child_session = 0;
    sp.spawn_token = -1;
    return proc_spawn(path, argv, &sp);
}

/* ==================== 会话管理 ==================== */

struct session {
    int used;
    uint32_t id;                 /* 内核会话 id */
    uint16_t uid;
    uint16_t gid;
    char username[32];
    uint32_t login_time;         /* Unix 秒 */
    int state;                   /* SESSION_STATE_* */
    int token_slot;              /* init 持有的登录令牌句柄 */
    int ctl_rd;                  /* init 侧控制管道读端 */
    int ctl_wr;                  /* init 侧写端（保持管道不 EOF） */
    int desk_h;                  /* 桌面进程句柄 */
    char env_user[48];
    char env_home[128];
    char env_desk[160];
    char *envp[7];
};

static struct session g_sessions[SESSION_MAX];
static uint32_t g_active_session = 0;
static char g_env_w[32] = "SCREEN_W=1024";
static char g_env_h[32] = "SCREEN_H=768";

static int64_t session_days_from_civil(int y, int m, int d) {
    y -= (m <= 2);
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy =
        (153u * (unsigned)(m + (m > 2 ? -3 : 9)) + 2u) / 5u + (unsigned)d - 1u;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static uint32_t session_now(void) {
    struct rtc_time t;
    memset(&t, 0, sizeof(t));
    if (rtc_get_time(&t) < 0) return 0;
    if (t.year < 1970 || t.month < 1 || t.month > 12 ||
        t.day < 1 || t.day > 31)
        return 0;
    int64_t days = session_days_from_civil((int)t.year, t.month, t.day);
    if (days < 0) return 0;
    return (uint32_t)(days * 86400 + (uint32_t)t.hour * 3600 +
                      (uint32_t)t.minute * 60 + t.second);
}

static struct session *session_find_by_name(const char *name) {
    for (int i = 0; i < SESSION_MAX; i++) {
        if (g_sessions[i].used &&
            strcmp(g_sessions[i].username, name) == 0)
            return &g_sessions[i];
    }
    return NULL;
}

static struct session *session_find_by_id(uint32_t id) {
    for (int i = 0; i < SESSION_MAX; i++) {
        if (g_sessions[i].used && g_sessions[i].id == id)
            return &g_sessions[i];
    }
    return NULL;
}

static struct session *session_alloc(void) {
    for (int i = 0; i < SESSION_MAX; i++) {
        if (!g_sessions[i].used) {
            memset(&g_sessions[i], 0, sizeof(g_sessions[i]));
            g_sessions[i].ctl_rd = -1;
            g_sessions[i].ctl_wr = -1;
            g_sessions[i].desk_h = -1;
            g_sessions[i].token_slot = -1;
            return &g_sessions[i];
        }
    }
    return NULL;
}

/* 通知 WM 切换前台会话（只接受 init/PID 1）。 */
static void wm_set_session(uint32_t sid) {
    int inbox = pipe_open(WM_INBOX_NAME, 1);
    if (inbox < 0) return;
    struct wm_set_session_request req;
    memset(&req, 0, sizeof(req));
    req.magic = WM_MAGIC;
    req.type = WM_REQ_SET_SESSION;
    req.owner_pid = (uint32_t)proc_getpid();
    req.session_id = sid;
    pipe_write(inbox, &req, sizeof(req));
    pipe_close(inbox);
}

/* 为会话启动桌面：绑定会话 id、令牌槽位和控制管道。 */
static int session_start_desktop(struct session *s) {
    if (!s || !s->used) return -1;

    if (s->ctl_rd < 0) {
        int fds[2];
        if (pipe_create(fds) < 0) return -1;
        s->ctl_rd = fds[0];
        s->ctl_wr = fds[1];
    }

    static const char session_path[] =
        "PATH=SYS:/SYSTEM/BIN;SYS:/SYSTEM/TOOLS;SYS:/APPS;SYS:/SYSTEM/DEV";

    snprintf(s->env_user, sizeof(s->env_user), "USER=%s", s->username);
    snprintf(s->env_home, sizeof(s->env_home), "HOME=SYS:/USERS/%s",
             s->username);
    snprintf(s->env_desk, sizeof(s->env_desk),
             "DESKTOP=SYS:/USERS/%s/desktop", s->username);
    s->envp[0] = g_env_w;
    s->envp[1] = g_env_h;
    s->envp[2] = s->env_user;
    s->envp[3] = s->env_home;
    s->envp[4] = s->env_desk;
    s->envp[5] = (char*)session_path;
    s->envp[6] = NULL;

    char *desk_argv[] = { "DESKTOP", NULL };
    struct spawn_params sp;
    memset(&sp, 0, sizeof(sp));
    sp.size = sizeof(sp);
    sp.in_fd = sp.out_fd = sp.err_fd = SPAWN_FD_INHERIT;
    sp.in_pipe = sp.out_pipe = sp.err_pipe = -1;
    sp.in_pty = sp.out_pty = sp.err_pty = -1;
    sp.envp = (uint32_t)s->envp;
    sp.child_class = CLASS_SERVICE;
    sp.child_caps = 0;
    sp.child_uid = SPAWN_CRED_INHERIT;
    sp.child_gid = SPAWN_CRED_INHERIT;
    sp.child_session = s->id;       /* 进程属于该登录会话 */
    sp.spawn_token = s->token_slot; /* 凭证从该会话的登录令牌派生 */
    sp.inherit_count = 3;
    sp.inherit_from[0] = s->ctl_wr;
    sp.inherit_to[0] = SESSION_CTL_HANDLE;
    /* 账户管理通道：DESKTOP 只负责把句柄转交给 SETTINGS。 */
    sp.inherit_from[1] = g_auth_admin_req_wr;
    sp.inherit_to[1] = AUTH_ADMIN_SESSION_REQ_HANDLE;
    sp.inherit_from[2] = g_auth_admin_rep_rd;
    sp.inherit_to[2] = AUTH_ADMIN_SESSION_REP_HANDLE;

    int h = proc_spawn("SYS:/SYSTEM/BIN/DESKTOP", desk_argv, &sp);
    s->desk_h = h;
    dprintf(2, "init: session %u desktop handle=%d uid=%u gid=%u\n",
            s->id, h, s->uid, s->gid);
    return h;
}

/* 结束会话：终止全部会话进程并释放会话资源。 */
static void session_remove(struct session *s) {
    if (!s || !s->used) return;

    dprintf(2, "init: session %u (%s) ending\n", s->id, s->username);
    sys_session_kill(s->id);
    if (s->desk_h >= 0) {
        int st = 0;
        proc_wait(s->desk_h, &st, 1000);
        proc_close(s->desk_h);
        s->desk_h = -1;
    }
    if (s->token_slot >= 0) {
        sys_token_close(s->token_slot);
        s->token_slot = -1;
    }
    if (s->ctl_rd >= 0) { pipe_close(s->ctl_rd); s->ctl_rd = -1; }
    if (s->ctl_wr >= 0) { pipe_close(s->ctl_wr); s->ctl_wr = -1; }
    s->used = 0;
    if (g_active_session == s->id) g_active_session = 0;
}

/* 从成功管道读取并校验 LOGIN_SUCCESS 帧。
 * 返回 1 = 收到有效登录，0 = 暂无完整帧。
 * 单独封装的原因：LOGON 可能写完帧立即退出，init 必须在回收终端
 * 前后各排空一次管道，否则帧会随管道关闭被丢弃（竞态）。 */
static int login_consume_frame(int fd, unsigned char *window,
                               unsigned int *filled,
                               char *name, unsigned int name_size,
                               unsigned int *uid, unsigned int *gid,
                               int *token) {
    const unsigned int wsize = sizeof(struct login_success_message);
    if (fd < 0 || !window || !filled) return 0;

    while (pipe_avail(fd) > 0) {
        char byte;
        if (pipe_read(fd, &byte, 1) != 1) break;
        if (*filled < wsize) {
            window[(*filled)++] = (unsigned char)byte;
        } else {
            memmove(window, window + 1, wsize - 1);
            window[wsize - 1] = (unsigned char)byte;
        }
        if (*filled != wsize) continue;

        const struct login_success_message *m =
            (const struct login_success_message *)window;
        int valid = 1;
        if (m->magic != LOGIN_SUCCESS_MAGIC ||
            m->version != LOGIN_SUCCESS_VERSION ||
            m->username_len == 0 || m->username_len > 31 ||
            m->uid > 0xFFFFu || m->gid > 0xFFFFu ||
            m->token_handle < 0 || m->token_handle >= 8 ||
            m->username[m->username_len] != '\0')
            valid = 0;
        for (unsigned int i = 0; valid && i < m->username_len; i++) {
            char c = m->username[i];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-' ||
                  c == '.'))
                valid = 0;
        }
        if (valid) {
            unsigned int n = m->username_len;
            if (n >= name_size) n = name_size - 1;
            memcpy(name, m->username, n);
            name[n] = '\0';
            *uid = m->uid;
            *gid = m->gid;
            *token = m->token_handle;
            *filled = 0;
            return 1;
        }
        /* 伪帧/损坏帧：丢弃窗口，继续扫描后续字节。 */
        *filled = 0;
    }
    return 0;
}

/* 登录成功：复用同名会话（锁屏/切换回来）或创建新会话。 */
static void handle_login_success(const char *name, uint16_t uid, uint16_t gid,
                                 int token_slot) {
    struct session *s = session_find_by_name(name);

    if (s) {
        /* 重新认证同一个用户：刷新令牌，恢复为前台会话。 */
        if (s->token_slot >= 0 && s->token_slot != token_slot)
            sys_token_close(s->token_slot);
        s->token_slot = token_slot;
        s->state = SESSION_STATE_ACTIVE;
        if (s->desk_h < 0)
            session_start_desktop(s);
    } else {
        s = session_alloc();
        if (!s) {
            dprintf(2, "init: session table full, login rejected\n");
            if (token_slot >= 0) sys_token_close(token_slot);
            return;
        }
        int id = sys_session_create();
        if (id <= 0) {
            dprintf(2, "init: session_create failed (%d)\n", id);
            s->used = 0;
            if (token_slot >= 0) sys_token_close(token_slot);
            return;
        }
        s->used = 1;
        s->id = (uint32_t)id;
        s->uid = uid;
        s->gid = gid;
        strncpy(s->username, name, sizeof(s->username) - 1);
        s->login_time = session_now();
        s->state = SESSION_STATE_ACTIVE;
        s->token_slot = token_slot;
        session_start_desktop(s);
        dprintf(2, "init: session %u created user=%s uid=%u login_time=%u\n",
                s->id, s->username, s->uid, s->login_time);
    }

    /* 其他会话保留进程，退到后台锁定状态。 */
    for (int i = 0; i < SESSION_MAX; i++) {
        struct session *o = &g_sessions[i];
        if (o->used && o != s && o->state == SESSION_STATE_ACTIVE)
            o->state = SESSION_STATE_LOCKED;
    }

    g_active_session = s->id;
    wm_set_session(s->id);
    dprintf(2, "init: session %u active user=%s uid=%u\n",
            s->id, s->username, s->uid);
}

/* 启动认证服务：root + CAP_AUTH_SERVICE，独占账户库。
 * 四条匿名管道的固定端以精确句柄继承交给 AUTH：
 *   0/1 = 登录请求/应答，2/3 = 账户管理请求/应答。 */
static int spawn_auth_service(int req_rd, int rep_wr,
                              int admin_req_rd, int admin_rep_wr) {
    char *auth_argv[] = { "AUTH", NULL };
    struct spawn_params sp;
    memset(&sp, 0, sizeof(sp));
    sp.size = sizeof(sp);
    sp.in_fd = sp.out_fd = sp.err_fd = SPAWN_FD_INHERIT;
    sp.in_pipe = sp.out_pipe = sp.err_pipe = -1;
    sp.in_pty = sp.out_pty = sp.err_pty = -1;
    sp.child_class = CLASS_SERVICE;
    sp.child_caps = CAP_AUTH_SERVICE;
    /* 认证服务始终属于系统会话，且不继承任何登录令牌（必须保持 root
     * 才能读写 0600 的账户库）。 */
    sp.child_session = 0;
    sp.spawn_token = -1;
    sp.inherit_count = 4;
    sp.inherit_from[0] = req_rd;
    sp.inherit_to[0]   = AUTH_REQ_HANDLE;
    sp.inherit_from[1] = rep_wr;
    sp.inherit_to[1]   = AUTH_REP_HANDLE;
    sp.inherit_from[2] = admin_req_rd;
    sp.inherit_to[2]   = AUTH_ADMIN_REQ_HANDLE;
    sp.inherit_from[3] = admin_rep_wr;
    sp.inherit_to[3]   = AUTH_ADMIN_REP_HANDLE;
    return proc_spawn("SYS:/SYSTEM/BIN/AUTHD", auth_argv, &sp);
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;

    char *wm_argv[] = { "WM", NULL };
    char *dhcp_argv[] = { "DHCPCLIENT", NULL };
    char *devmgr_argv[] = { "DEVMGR", NULL };

    unsigned int screen_w = (unsigned int)atoi(getenv("SCREEN_W")
                                                ? getenv("SCREEN_W") : "1024");
    unsigned int screen_h = (unsigned int)atoi(getenv("SCREEN_H")
                                                ? getenv("SCREEN_H") : "768");
    if (screen_w == 0) screen_w = 1024;
    if (screen_h == 0) screen_h = 768;

    /* 认证服务通道：init 持有全部端，AUTH / LOGON / SETTINGS 只拿到
     * 各自需要的一端。句柄没有名字，其他进程无法打开或伪造消息。 */
    int auth_req[2] = { -1, -1 };   /* [0]=AUTH 读, [1]=LOGON 写 */
    int auth_rep[2] = { -1, -1 };   /* [0]=LOGON 读, [1]=AUTH 写 */
    int auth_admin_req[2] = { -1, -1 }; /* [0]=AUTH 读, [1]=DESKTOP 写 */
    int auth_admin_rep[2] = { -1, -1 }; /* [0]=DESKTOP 读, [1]=AUTH 写 */
    int auth_h = -1;
    if (pipe_create(auth_req) < 0 || pipe_create(auth_rep) < 0 ||
        pipe_create(auth_admin_req) < 0 || pipe_create(auth_admin_rep) < 0) {
        dprintf(2, "init: could not create authentication channels\n");
        return 1;
    }
    g_auth_req_wr = auth_req[1];
    g_auth_rep_rd = auth_rep[0];
    g_auth_admin_req_wr = auth_admin_req[1];
    g_auth_admin_rep_rd = auth_admin_rep[0];
    auth_h = spawn_auth_service(auth_req[0], auth_rep[1],
                                auth_admin_req[0], auth_admin_rep[1]);
    dprintf(2, "init: AUTH service handle=%d\n", auth_h);

    int wm_h = -1;
    int dhcp_h = -1;
    int devmgr_h = -1;
    int login_h = -1;
    int login_success_fd = -1;
    unsigned int login_generation = 0;
    char login_shm_name[16] = {0};
    char login_event_name[16] = {0};
    unsigned char auth_window[sizeof(struct login_success_message)];
    unsigned int auth_filled = 0;
    int login_needed = 1;

    snprintf(g_env_w, sizeof(g_env_w), "SCREEN_W=%u", screen_w);
    snprintf(g_env_h, sizeof(g_env_h), "SCREEN_H=%u", screen_h);

    /* WM 必须先启动并 claim fb/input；DHCP 属于系统会话。 */
    wm_h = spawn_system_service("SYS:/SYSTEM/BIN/WM", wm_argv, NULL,
                                CLASS_SERVICE, CAP_DISPLAY | CAP_MMIO);
    dprintf(2, "init: WM handle=%d\n", wm_h);
    dhcp_h = spawn_system_service("SYS:/SYSTEM/BIN/DHCPCLIENT", dhcp_argv, NULL,
                                  CLASS_SERVICE, 0);
    dprintf(2, "init: DHCP client handle=%d\n", dhcp_h);
    devmgr_h = spawn_system_service("SYS:/SYSTEM/BIN/DEVMGR", devmgr_argv, NULL,
                                    CLASS_SERVICE, 0);
    dprintf(2, "init: DEVMGR handle=%d\n", devmgr_h);
    sys_sleep_ms(100);

    /* init 主循环：监督系统服务、登录窗口、会话控制与桌面进程。 */
    for (;;) {
        int status = 0;

        /* 认证服务监督（始终以 root、系统会话重启）。 */
        if (auth_h < 0) {
            auth_h = spawn_auth_service(auth_req[0], auth_rep[1],
                                        auth_admin_req[0], auth_admin_rep[1]);
            if (auth_h < 0) sys_sleep_ms(500);
        } else if (proc_wait(auth_h, &status, 5) == OK) {
            proc_close(auth_h);
            dprintf(2, "init: AUTH exited status=%d, restart\n", status);
            auth_h = spawn_auth_service(auth_req[0], auth_rep[1],
                                        auth_admin_req[0], auth_admin_rep[1]);
            sys_sleep_ms(100);
        }

        /* WM 监督；重启后恢复前台会话过滤。 */
        if (wm_h < 0) {
            wm_h = spawn_system_service("SYS:/SYSTEM/BIN/WM", wm_argv, NULL,
                                        CLASS_SERVICE, CAP_DISPLAY | CAP_MMIO);
            if (wm_h >= 0) {
                sys_sleep_ms(100);
                wm_set_session(g_active_session);
            } else {
                sys_sleep_ms(500);
            }
        } else if (proc_wait(wm_h, &status, 5) == OK) {
            proc_close(wm_h);
            dprintf(2, "init: WM exited status=%d, restart\n", status);
            wm_h = spawn_system_service("SYS:/SYSTEM/BIN/WM", wm_argv, NULL,
                                        CLASS_SERVICE, CAP_DISPLAY | CAP_MMIO);
            if (wm_h >= 0) {
                sys_sleep_ms(100);
                wm_set_session(g_active_session);
            }
        }

        if (dhcp_h >= 0 && proc_wait(dhcp_h, &status, 5) == OK) {
            proc_close(dhcp_h);
            dprintf(2, "init: DHCP exited status=%d (not restarted)\n", status);
            dhcp_h = -1;
        }

        /* 设备管理器常驻；异常退出后由 init 拉起。 */
        if (devmgr_h < 0) {
            devmgr_h = spawn_system_service("SYS:/SYSTEM/BIN/DEVMGR",
                                            devmgr_argv, NULL,
                                            CLASS_SERVICE, 0);
            if (devmgr_h < 0) sys_sleep_ms(500);
        } else if (proc_wait(devmgr_h, &status, 5) == OK) {
            proc_close(devmgr_h);
            dprintf(2, "init: DEVMGR exited status=%d, restart\n", status);
            devmgr_h = spawn_system_service("SYS:/SYSTEM/BIN/DEVMGR",
                                            devmgr_argv, NULL,
                                            CLASS_SERVICE, 0);
            sys_sleep_ms(100);
        }

        /* 需要登录且当前没有登录窗口时启动一个。 */
        if (login_needed && login_h < 0) {
            login_h = spawn_login_window(screen_w, screen_h,
                                         ++login_generation,
                                         &login_success_fd,
                                         login_shm_name,
                                         sizeof(login_shm_name),
                                         login_event_name,
                                         sizeof(login_event_name));
            if (login_h < 0) {
                dprintf(2, "init: LOGON terminal start failed (%d), retry\n",
                        login_h);
                cleanup_login_pipe(&login_success_fd);
                auth_filled = 0;
                sys_sleep_ms(500);
            } else {
                dprintf(2, "init: login terminal handle=%d\n", login_h);
            }
        }

        /* 扫描登录成功帧。 */
        int got_login = 0;
        char got_name[32] = {0};
        unsigned int got_uid = 0, got_gid = 0;
        int got_token = -1;
        got_login = login_consume_frame(login_success_fd, auth_window,
                                        &auth_filled, got_name,
                                        sizeof(got_name), &got_uid, &got_gid,
                                        &got_token);

        /* 回收登录窗口：成功后关闭；未认证就关闭则重新打开（锁屏保持）。 */
        int login_exited = 0;
        if (login_h >= 0 && !got_login &&
            proc_wait(login_h, &status, 5) == OK)
            login_exited = 1;

        /* LOGON 可能刚写完帧就退出：回收终端前再排空一次管道，
         * 避免“帧已到但管道随终端关闭被丢弃”的竞态。 */
        if (login_exited && !got_login) {
            got_login = login_consume_frame(login_success_fd, auth_window,
                                            &auth_filled, got_name,
                                            sizeof(got_name), &got_uid,
                                            &got_gid, &got_token);
        }

        if (got_login || login_exited) {
            cleanup_login_pipe(&login_success_fd);
            if (login_h >= 0) {
                if (got_login) {
                    int event_fd = login_event_name[0]
                        ? pipe_open(login_event_name, 1) : -1;
                    if (event_fd >= 0) {
                        struct wm_event close_event;
                        memset(&close_event, 0, sizeof(close_event));
                        close_event.type = WM_EV_CLOSE_REQUEST;
                        pipe_write(event_fd, &close_event,
                                   sizeof(close_event));
                        pipe_close(event_fd);
                    }
                    int wait_result = proc_wait(login_h, &status, 1000);
                    if (wait_result != OK) {
                        proc_kill(login_h, SIGKILL);
                        proc_wait(login_h, &status, 500);
                    }
                }
                proc_close(login_h);
                login_h = -1;
            }
            if (login_shm_name[0]) {
                sys_shm_unlink(login_shm_name);
                login_shm_name[0] = '\0';
            }
            if (login_event_name[0]) {
                pipe_unlink(login_event_name);
                login_event_name[0] = '\0';
            }
            auth_filled = 0;

            if (got_login) {
                login_needed = 0;
                handle_login_success(got_name, (uint16_t)got_uid,
                                     (uint16_t)got_gid, got_token);
            } else {
                dprintf(2, "init: login window closed before authentication\n");
            }
        }

        /* 会话控制请求（锁定 / 注销 / 切换用户）。 */
        for (int i = 0; i < SESSION_MAX; i++) {
            struct session *s = &g_sessions[i];
            if (!s->used || s->ctl_rd < 0) continue;
            while (pipe_avail(s->ctl_rd) >=
                   (int)sizeof(struct session_ctl_request)) {
                struct session_ctl_request req;
                if (pipe_read(s->ctl_rd, &req, sizeof(req)) !=
                    (int)sizeof(req))
                    break;
                if (req.magic != SESSION_CTL_MAGIC) continue;

                if (req.action == SESSION_ACT_LOGOUT) {
                    dprintf(2, "init: session %u logout request\n", s->id);
                    int was_active = (g_active_session == s->id);
                    session_remove(s);
                    if (was_active) {
                        g_active_session = 0;
                        wm_set_session(0);
                    }
                    login_needed = 1;
                } else if (req.action == SESSION_ACT_LOCK ||
                           req.action == SESSION_ACT_SWITCH) {
                    dprintf(2, "init: session %u %s request\n", s->id,
                            req.action == SESSION_ACT_LOCK ? "lock" : "switch");
                    s->state = SESSION_STATE_LOCKED;
                    login_needed = 1;
                }
            }
        }

        /* 桌面异常退出：同一会话内重新拉起（注销会先移除会话）。 */
        for (int i = 0; i < SESSION_MAX; i++) {
            struct session *s = &g_sessions[i];
            if (!s->used || s->desk_h < 0) continue;
            if (proc_wait(s->desk_h, &status, 5) == OK) {
                proc_close(s->desk_h);
                s->desk_h = -1;
                if (s->state == SESSION_STATE_DISCONNECTED) continue;
                dprintf(2,
                        "init: session %u desktop exited status=%d, restart\n",
                        s->id, status);
                if (s->token_slot >= 0) session_start_desktop(s);
            }
        }

        if (g_active_session == 0 && login_h < 0) login_needed = 1;

        sys_sleep_ms(40);
    }
    return 0;
}
