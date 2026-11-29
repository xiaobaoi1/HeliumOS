#include "syscall.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "errno.h"
#include <stdint.h>
#include "wm_proto.h"
#include "shm_layout.h"
#include "signal.h"

struct login_success_message {
    char token;
    char username[32];
};

static int spawn_login_window(unsigned int screen_w, unsigned int screen_h,
                              unsigned int generation, int *success_fd,
                              char *success_name, unsigned int success_size,
                              char *shm_out, unsigned int shm_out_size,
                              char *ev_out, unsigned int ev_out_size) {
    char shm_name[16], ev_name[16], width[8], height[8];
    snprintf(shm_name, sizeof(shm_name), "lg-%x-%x",
             (unsigned int)proc_getpid() & 0xFFFF, generation & 0xFFFF);
    snprintf(ev_name, sizeof(ev_name), "le-%x-%x",
             (unsigned int)proc_getpid() & 0xFFFF, generation & 0xFFFF);
    snprintf(success_name, success_size, "ls-%x-%x",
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

    pipe_unlink(success_name);
    int success_fds[2];
    if (pipe_named(success_name, success_fds) < 0) {
        sys_shm_unlink(shm_name);
        pipe_unlink(ev_name);
        return -1;
    }
    pipe_close(success_fds[1]);
    *success_fd = success_fds[0];

    snprintf(width, sizeof(width), "%u", screen_w);
    snprintf(height, sizeof(height), "%u", screen_h);
    char *term_argv[] = {
        "TERM", shm_name, width, height, ev_name, "SYS:/LOGON",
        success_name, NULL
    };
    struct spawn_params sp;
    memset(&sp, 0, sizeof(sp));
    sp.size = sizeof(sp);
    sp.in_fd = sp.out_fd = sp.err_fd = SPAWN_FD_INHERIT;
    sp.in_pipe = sp.out_pipe = sp.err_pipe = -1;
    sp.in_pty = sp.out_pty = sp.err_pty = -1;
    sp.child_class = CLASS_USER;
    int h = proc_spawn("SYS:/TERM", term_argv, &sp);
    if (h < 0) {
        pipe_close(*success_fd);
        *success_fd = -1;
        pipe_unlink(success_name);
        sys_shm_unlink(shm_name);
        pipe_unlink(ev_name);
        return h;
    }

    int inbox = pipe_open(WM_INBOX_NAME, 1);
    if (inbox < 0) {
        int ph = proc_open(sp.out_pid, PROC_TERMINATE);
        if (ph >= 0) {
            proc_kill(ph, SIGTERM);
            proc_close(ph);
        }
        proc_close(h);
        pipe_close(*success_fd);
        *success_fd = -1;
        pipe_unlink(success_name);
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
        pipe_unlink(success_name);
        sys_shm_unlink(shm_name);
        pipe_unlink(ev_name);
        return -1;
    }
    pipe_close(inbox);
    return h;
}

static void cleanup_login_pipe(int *success_fd, const char *success_name) {
    if (*success_fd >= 0) pipe_close(*success_fd);
    *success_fd = -1;
    if (success_name && success_name[0]) pipe_unlink(success_name);
}

static int spawn_service(const char *path, char *const argv[],
                         char *const envp[], uint32_t child_class,
                         uint32_t child_caps) {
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
    return proc_spawn(path, argv, &sp);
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

    int wm_h = -1;
    int desk_h = -1;
    int dhcp_h = -1;
    int login_h = -1;
    int login_success_fd = -1;
    unsigned int login_generation = 0;
    char login_success_name[16] = {0};
    char login_shm_name[16] = {0};
    char login_event_name[16] = {0};
    char login_username[32] = {0};
    int authenticated = 0;

    /* WM 必须先启动并 claim fb/input。 */
    wm_h = spawn_service("SYS:/WM", wm_argv, NULL,
                         CLASS_SERVICE, CAP_DISPLAY | CAP_MMIO);
    dprintf(2, "init: WM handle=%d\n", wm_h);
    sys_sleep_ms(100);

    /* Keep WM alive for the login terminal, but don't start the desktop or
     * network client until LOGON reports a successful password check. */
    while (!authenticated) {
        int status = 0;
        if (wm_h < 0) {
            wm_h = spawn_service("SYS:/WM", wm_argv, NULL,
                                 CLASS_SERVICE, CAP_DISPLAY | CAP_MMIO);
            if (wm_h < 0) {
                sys_sleep_ms(500);
                continue;
            }
            sys_sleep_ms(100);
        } else if (proc_wait(wm_h, &status, 5) == OK) {
            proc_close(wm_h);
            dprintf(2, "init: WM exited status=%d, restart\n", status);
            wm_h = spawn_service("SYS:/WM", wm_argv, NULL,
                                 CLASS_SERVICE, CAP_DISPLAY | CAP_MMIO);
            sys_sleep_ms(100);
        }

        if (login_h < 0) {
            login_h = spawn_login_window(screen_w, screen_h,
                                         ++login_generation,
                                         &login_success_fd,
                                         login_success_name,
                                         sizeof(login_success_name),
                                         login_shm_name,
                                         sizeof(login_shm_name),
                                         login_event_name,
                                         sizeof(login_event_name));
            if (login_h < 0) {
                dprintf(2, "init: LOGON terminal start failed (%d), retry\n",
                        login_h);
                cleanup_login_pipe(&login_success_fd, login_success_name);
                login_success_name[0] = '\0';
                sys_sleep_ms(500);
                continue;
            }
            dprintf(2, "init: login terminal handle=%d\n", login_h);
        }

        if (login_success_fd >= 0 &&
            pipe_avail(login_success_fd) >=
                (int)sizeof(struct login_success_message)) {
            struct login_success_message message;
            if (pipe_read(login_success_fd, &message, sizeof(message)) ==
                    sizeof(message) &&
                message.token == 'L' && message.username[0] &&
                message.username[31] == '\0') {
                int valid = 1;
                for (int i = 0; message.username[i]; i++) {
                    char c = message.username[i];
                    if (!((c >= 'a' && c <= 'z') ||
                          (c >= 'A' && c <= 'Z') ||
                          (c >= '0' && c <= '9') ||
                          c == '_' || c == '-' || c == '.')) {
                        valid = 0;
                        break;
                    }
                }
                if (valid) {
                    memcpy(login_username, message.username,
                           sizeof(login_username));
                    authenticated = 1;
                } else {
                    dprintf(2, "init: invalid username in login message\n");
                }
            }
        }
        if (authenticated) break;

        if (login_h >= 0 && proc_wait(login_h, &status, 5) == OK) {
            proc_close(login_h);
            login_h = -1;
            cleanup_login_pipe(&login_success_fd, login_success_name);
            sys_shm_unlink(login_shm_name);
            pipe_unlink(login_event_name);
            login_success_name[0] = '\0';
            login_shm_name[0] = '\0';
            login_event_name[0] = '\0';
            dprintf(2, "init: login window closed before authentication\n");
        }
        sys_sleep_ms(50);
    }

    cleanup_login_pipe(&login_success_fd, login_success_name);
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
    desk_h = spawn_service("SYS:/DESKTOP", desk_argv, desk_env,
                           CLASS_SERVICE, 0);
    dprintf(2, "init: DESKTOP handle=%d\n", desk_h);
    sys_sleep_ms(100);

    dhcp_h = spawn_service("SYS:/DHCPCLIENT", dhcp_argv, NULL,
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
            wm_h = spawn_service("SYS:/WM", wm_argv, NULL,
                                 CLASS_SERVICE, CAP_DISPLAY | CAP_MMIO);
        }
        if (desk_h >= 0 && proc_wait(desk_h, &status, 5) == OK) {
            proc_close(desk_h);
            dprintf(2, "init: DESKTOP exited status=%d, restart\n", status);
            desk_h = spawn_service("SYS:/DESKTOP", desk_argv, desk_env,
                                   CLASS_SERVICE, 0);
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
