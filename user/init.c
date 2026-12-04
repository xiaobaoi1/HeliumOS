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

/* 认证服务通道（init 保留全部四个端，以便 AUTH/LOGON 重启后继续复用） */
static int g_auth_req_wr = -1;   /* LOGON -> AUTH 写端 */
static int g_auth_rep_rd = -1;   /* AUTH -> LOGON 读端 */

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
        "TERM", shm_name, width, height, ev_name, "SYS:/LOGON",
        "AUTH=1", NULL
    };
    struct spawn_params sp;
    memset(&sp, 0, sizeof(sp));
    sp.size = sizeof(sp);
    sp.in_fd = sp.out_fd = sp.err_fd = SPAWN_FD_INHERIT;
    sp.in_pipe = sp.out_pipe = sp.err_pipe = -1;
    sp.in_pty = sp.out_pty = sp.err_pty = -1;
    /* 登录终端以 nobody 运行：LOGON 不再需要（也不允许）访问账户库。 */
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
    int h = proc_spawn("SYS:/TERM", term_argv, &sp);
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

static int spawn_service(const char *path, char *const argv[],
                         char *const envp[], uint32_t child_class,
                         uint32_t child_caps,
                         unsigned int uid, unsigned int gid) {
    struct spawn_params sp;
    memset(&sp, 0, sizeof(sp));
    sp.size = sizeof(sp);
    sp.in_fd = SPAWN_FD_INHERIT;
    sp.out_fd = SPAWN_FD_INHERIT;
    sp.err_fd = SPAWN_FD_INHERIT;
    sp.in_pipe = sp.out_pipe = sp.err_pipe = -1;
    sp.in_pty = sp.out_pty = sp.err_pty = -1;
    sp.envp = (uint32_t)envp;
    sp.child_class = child_class;
    sp.child_caps = child_caps;
    sp.child_uid = uid;
    sp.child_gid = gid;
    sp.child_groups = 0;
    sp.child_ngroups = 0;
    return proc_spawn(path, argv, &sp);
}

static int spawn_service_root(const char *path, char *const argv[],
                              char *const envp[], uint32_t child_class,
                              uint32_t child_caps) {
    return spawn_service(path, argv, envp, child_class, child_caps,
                         SPAWN_CRED_INHERIT, SPAWN_CRED_INHERIT);
}

/* 启动认证服务：root + CAP_AUTH_SERVICE，独占账户库。
 * 两条匿名管道的固定端以精确句柄继承交给 AUTH（句柄 0/1）。 */
static int spawn_auth_service(int req_rd, int rep_wr) {
    char *auth_argv[] = { "AUTH", NULL };
    struct spawn_params sp;
    memset(&sp, 0, sizeof(sp));
    sp.size = sizeof(sp);
    sp.in_fd = sp.out_fd = sp.err_fd = SPAWN_FD_INHERIT;
    sp.in_pipe = sp.out_pipe = sp.err_pipe = -1;
    sp.in_pty = sp.out_pty = sp.err_pty = -1;
    sp.child_class = CLASS_SERVICE;
    sp.child_caps = CAP_AUTH_SERVICE;
    sp.inherit_count = 2;
    sp.inherit_from[0] = req_rd;
    sp.inherit_to[0]   = AUTH_REQ_HANDLE;
    sp.inherit_from[1] = rep_wr;
    sp.inherit_to[1]   = AUTH_REP_HANDLE;
    return proc_spawn("SYS:/AUTHD", auth_argv, &sp);
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;

    char desk_screen_w[32] = "SCREEN_W=1024";
    char desk_screen_h[32] = "SCREEN_H=768";
    char desk_user[48] = "USER=";
    char desk_home[128] = "HOME=SYS:/USERS/";
    char desk_path[160] = "DESKTOP=SYS:/USERS/UNKNOWN/desktop";
    const char *w = getenv("SCREEN_W");
    const char *h = getenv("SCREEN_H");
    if (w) snprintf(desk_screen_w, sizeof(desk_screen_w), "SCREEN_W=%s", w);
    if (h) snprintf(desk_screen_h, sizeof(desk_screen_h), "SCREEN_H=%s", h);
    char *desk_env[] = { desk_screen_w, desk_screen_h, desk_user,
                         desk_home, desk_path, NULL };

    char *wm_argv[] = { "WM", NULL };
    char *desk_argv[] = { "DESKTOP", NULL };
    char *dhcp_argv[] = { "DHCPCLIENT", NULL };

    unsigned int screen_w = (unsigned int)atoi(getenv("SCREEN_W")
                                                ? getenv("SCREEN_W") : "1024");
    unsigned int screen_h = (unsigned int)atoi(getenv("SCREEN_H")
                                                ? getenv("SCREEN_H") : "768");
    if (screen_w == 0) screen_w = 1024;
    if (screen_h == 0) screen_h = 768;

    /* 认证服务通道：init 持有全部四个端，AUTH / LOGON 只拿到各自
     * 需要的一端。句柄没有名字，其他进程无法打开或伪造认证消息。 */
    int auth_req[2] = { -1, -1 };   /* [0]=AUTH 读, [1]=LOGON 写 */
    int auth_rep[2] = { -1, -1 };   /* [0]=LOGON 读, [1]=AUTH 写 */
    int auth_h = -1;
    if (pipe_create(auth_req) < 0 || pipe_create(auth_rep) < 0) {
        dprintf(2, "init: could not create authentication channels\n");
        return 1;
    }
    g_auth_req_wr = auth_req[1];
    g_auth_rep_rd = auth_rep[0];
    auth_h = spawn_auth_service(auth_req[0], auth_rep[1]);
    dprintf(2, "init: AUTH service handle=%d\n", auth_h);

    int wm_h = -1;
    int desk_h = -1;
    int dhcp_h = -1;
    int login_h = -1;
    int login_success_fd = -1;
    unsigned int login_generation = 0;
    char login_shm_name[16] = {0};
    char login_event_name[16] = {0};
    char login_username[32] = {0};
    unsigned int login_uid = 0;
    unsigned int login_gid = 0;
    unsigned char auth_window[sizeof(struct login_success_message)];
    unsigned int auth_filled = 0;
    int authenticated = 0;

    /* WM 必须先启动并 claim fb/input。 */
    wm_h = spawn_service_root("SYS:/WM", wm_argv, NULL,
                              CLASS_SERVICE, CAP_DISPLAY | CAP_MMIO);
    dprintf(2, "init: WM handle=%d\n", wm_h);
    sys_sleep_ms(100);

    /* Keep WM alive for the login terminal, but don't start the desktop or
     * network client until LOGON reports a successful password check. */
    while (!authenticated) {
        int status = 0;
        /* 认证服务在登录完成前由 init 监督重启（此时 init 尚无令牌，
         * 重启后的 AUTH 仍然是 root，可继续独占账户库）。 */
        if (auth_h < 0) {
            auth_h = spawn_auth_service(auth_req[0], auth_rep[1]);
            if (auth_h < 0) sys_sleep_ms(500);
        } else if (proc_wait(auth_h, &status, 5) == OK) {
            proc_close(auth_h);
            dprintf(2, "init: AUTH exited status=%d, restart\n", status);
            auth_h = spawn_auth_service(auth_req[0], auth_rep[1]);
            sys_sleep_ms(100);
        }
        if (wm_h < 0) {
            wm_h = spawn_service_root("SYS:/WM", wm_argv, NULL,
                                      CLASS_SERVICE, CAP_DISPLAY | CAP_MMIO);
            if (wm_h < 0) {
                sys_sleep_ms(500);
                continue;
            }
            sys_sleep_ms(100);
        } else if (proc_wait(wm_h, &status, 5) == OK) {
            proc_close(wm_h);
            dprintf(2, "init: WM exited status=%d, restart\n", status);
            wm_h = spawn_service_root("SYS:/WM", wm_argv, NULL,
                                      CLASS_SERVICE, CAP_DISPLAY | CAP_MMIO);
            sys_sleep_ms(100);
        }

        if (login_h < 0) {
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
                continue;
            }
            dprintf(2, "init: login terminal handle=%d\n", login_h);
        }

        /* 在字节流中逐字节扫描 LOGIN_SUCCESS 帧。
         * LOGON 的 stderr 上可能混有普通日志，因此不能假设帧从管道
         * 起始处对齐。 */
        while (login_success_fd >= 0 && pipe_avail(login_success_fd) > 0) {
            char byte;
            if (pipe_read(login_success_fd, &byte, 1) != 1) break;
            if (auth_filled < sizeof(auth_window)) {
                auth_window[auth_filled++] = (unsigned char)byte;
            } else {
                memmove(auth_window, auth_window + 1, sizeof(auth_window) - 1);
                auth_window[sizeof(auth_window) - 1] = (unsigned char)byte;
            }
            if (auth_filled == sizeof(auth_window)) {
                const struct login_success_message *m =
                    (const struct login_success_message *)auth_window;
                if (m->magic == LOGIN_SUCCESS_MAGIC &&
                    m->version == LOGIN_SUCCESS_VERSION &&
                    m->username_len > 0 &&
                    m->username_len <= 31 &&
                    m->uid <= 0xFFFFu && m->gid <= 0xFFFFu &&
                    m->username[m->username_len] == '\0') {
                    int valid = 1;
                    for (unsigned int i = 0; i < m->username_len; i++) {
                        char c = m->username[i];
                        if (!((c >= 'a' && c <= 'z') ||
                              (c >= 'A' && c <= 'Z') ||
                              (c >= '0' && c <= '9') ||
                              c == '_' || c == '-' || c == '.')) {
                            valid = 0;
                            break;
                        }
                    }
                    if (valid) {
                        memcpy(login_username, m->username,
                               sizeof(login_username));
                        login_uid = m->uid;
                        login_gid = m->gid;
                        authenticated = 1;
                        break;
                    }
                }
                /* 伪帧/损坏帧：丢弃窗口，继续扫描后续字节。 */
                auth_filled = 0;
            }
        }
        if (authenticated) break;

        if (login_h >= 0 && proc_wait(login_h, &status, 5) == OK) {
            proc_close(login_h);
            login_h = -1;
            cleanup_login_pipe(&login_success_fd);
            sys_shm_unlink(login_shm_name);
            pipe_unlink(login_event_name);
            login_shm_name[0] = '\0';
            login_event_name[0] = '\0';
            auth_filled = 0;
            dprintf(2, "init: login window closed before authentication\n");
        }
        sys_sleep_ms(50);
    }

    cleanup_login_pipe(&login_success_fd);
    if (login_h >= 0) {
        int event_fd = login_event_name[0]
            ? pipe_open(login_event_name, 1) : -1;
        if (event_fd >= 0) {
            struct wm_event close_event;
            memset(&close_event, 0, sizeof(close_event));
            close_event.type = WM_EV_CLOSE_REQUEST;
            if (pipe_write(event_fd, &close_event, sizeof(close_event)) !=
                sizeof(close_event))
                dprintf(2, "init: could not close login window cleanly\n");
            pipe_close(event_fd);
        } else {
            dprintf(2, "init: login window event pipe unavailable (%d)\n",
                    event_fd);
        }
        int status = 0;
        int wait_result = proc_wait(login_h, &status, 1000);
        if (wait_result != OK) {
            dprintf(2, "init: login terminal did not stop cleanly (%d)\n",
                    wait_result);
            int stop_result = proc_kill(login_h, SIGTERM);
            int force_result = proc_kill(login_h, SIGKILL);
            int force_wait = proc_wait(login_h, &status, 1000);
            if (stop_result < 0 || force_result < 0 || force_wait != OK)
                dprintf(2, "init: failed to reap login terminal (%d, %d, %d)\n",
                        stop_result, force_result, force_wait);
        }
        proc_close(login_h);
        login_h = -1;
    }
    if (login_shm_name[0]) sys_shm_unlink(login_shm_name);
    if (login_event_name[0]) pipe_unlink(login_event_name);
    dprintf(2, "init: authentication succeeded\n");
    snprintf(desk_user, sizeof(desk_user), "USER=%s", login_username);
    snprintf(desk_home, sizeof(desk_home), "HOME=SYS:/USERS/%s",
             login_username);
    snprintf(desk_path, sizeof(desk_path),
             "DESKTOP=SYS:/USERS/%s/desktop", login_username);
    /* 桌面凭证从登录令牌派生：LOGON 已把令牌转交给 init，
     * spawn 时子进程自动继承令牌并以其 uid/gid 运行。 */
    desk_h = spawn_service("SYS:/DESKTOP", desk_argv, desk_env,
                           CLASS_SERVICE, 0, SPAWN_CRED_INHERIT,
                           SPAWN_CRED_INHERIT);
    dprintf(2, "init: DESKTOP handle=%d uid=%u gid=%u\n",
            desk_h, login_uid, login_gid);
    sys_sleep_ms(100);

    dhcp_h = spawn_service_root("SYS:/DHCPCLIENT", dhcp_argv, NULL,
                                CLASS_SERVICE, 0);
    dprintf(2, "init: DHCP client handle=%d\n", dhcp_h);

    /* 默认 TTY 上没有 PTY 行规程，直接跑 SHELL 会立即 EOF；
     * Terminal 由桌面启动，这里不再启动裸 shell。 */

    /* init 作为 PID 1：服务退出后重新拉起，避免桌面/终端永久消失。 */
    for (;;) {
        int status = 0;
        if (wm_h >= 0 && proc_wait(wm_h, &status, 5) == OK) {
            proc_close(wm_h);
            dprintf(2, "init: WM exited status=%d, restart\n", status);
            wm_h = spawn_service_root("SYS:/WM", wm_argv, NULL,
                                      CLASS_SERVICE, CAP_DISPLAY | CAP_MMIO);
        }
        if (desk_h >= 0 && proc_wait(desk_h, &status, 5) == OK) {
            proc_close(desk_h);
            dprintf(2, "init: DESKTOP exited status=%d, restart\n", status);
            desk_h = spawn_service("SYS:/DESKTOP", desk_argv, desk_env,
                                   CLASS_SERVICE, 0, SPAWN_CRED_INHERIT,
                                   SPAWN_CRED_INHERIT);
        }
        if (dhcp_h >= 0 && proc_wait(dhcp_h, &status, 5) == OK) {
            proc_close(dhcp_h);
            dprintf(2, "init: DHCP exited status=%d (not restarted)\n", status);
            dhcp_h = -1;
        }
        sys_sleep_ms(50);
    }
    return 0;
}
