/*
 * taskmgr.c —— HeliumOS 图形任务管理器
 *
 * 修正：
 *   1. 启动时调用 wm_font_load()，修复文字不显示。
 *   2. 启动后先绘制空列表，避免因拉取进程表慢导致窗口黑屏。
 *   3. 响应 WM_EV_RESIZE：创建新共享内存并发送 WM_REQ_RESIZE，
 *      修复窗口最大化/调整大小后，右下角大面积黑屏的问题。
 *   4. 共享内存名称使用较短的 tm-s-<pid>-<seq>，防止越界截断。
 */

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <signal.h>

#include "syscall.h"
#include "wm_proto.h"
#include "wm_theme.h"
#include "wm_font.h"
#include "shm_layout.h"

/* ============================================================
 * 配置
 * ============================================================ */
#define WIN_W          920
#define WIN_H          480
#define HDR_H          28
#define ROW_H          20
#define MAX_PROCS      64
#define CPU_HISTORY    60
#define SIDEBAR_W      176
#define FRAME_MS       16
#define REFRESH_FRAMES 62           /* ~1s @16ms */
#define ESC_TIMEOUT_FRAMES 3

enum {
    PAGE_PROCESSES,
    PAGE_PERFORMANCE,
};

enum {
    COL_PID    = 12,
    COL_PPID   = 80,
    COL_CLASS  = 132,
    COL_STATE  = 192,
    COL_CAPS   = 238,
    COL_CPU    = 292,
    COL_MEM    = 352,
    COL_IMAGE  = 430,
};

#define COLOR_BG        0x1E1E1E
#define COLOR_HEADER    0x2E3A4E
#define COLOR_SELECTED  0x3A4E6A
#define COLOR_SIDEBAR   0x171C26
#define COLOR_SIDEBAR_HI 0x29384D
#define COLOR_PANEL     0x252B36
#define COLOR_GRID      0x3B4350
#define COLOR_ACCENT    0x55C2A3
#define COLOR_MUTED     0x8994A5
#define COLOR_FG        0xCCCCCC
#define COLOR_FG_BOLD   0xE0E0E0
#define COLOR_STATUS    0xFFCC66
#define COLOR_WHITE     0xFFFFFF

/* ============================================================
 * WM 客户端
 * ============================================================ */
typedef struct {
    int              inbox_w;
    int              ev_rd;
    int              shm_id;
    unsigned int    *shm_map;
    struct shm_hdr  *shm;
    unsigned int    *pixels;
    char             shm_name[16];
    char             ev_name[16];
    int              cw, ch;
} wm_client_t;

static wm_client_t g_wm = {
    .inbox_w = -1, .ev_rd = -1, .shm_id = -1,
    .shm_map = NULL, .shm = NULL, .pixels = NULL,
    .shm_name = {0}, .ev_name = {0},
    .cw = WIN_W, .ch = WIN_H,
};

static struct {
    struct proc_info row[MAX_PROCS];
    struct proc_stats stats[MAX_PROCS];
    uint16_t         cpu_permille[MAX_PROCS];
    uint16_t         cpu_history[CPU_HISTORY];
    uint8_t          stats_valid[MAX_PROCS];
    int              count;
    int              selected;
    int              scroll;
    int              page;
    int              cpu_history_count;
    int              cpu_history_next;
    int              quitting;
    uint64_t         last_sample_ticks;
    uint16_t         system_cpu_permille;
    char             status[128];
} g = { .selected = -1 };

/* 用于生成不重复的短共享内存名 */
static int g_shm_seq = 1;

/* ============================================================
 * ESC 序列状态机
 * ============================================================ */
enum {
    ESC_NONE, ESC_WAIT, ESC_CSI, ESC_CSI_NUM,
};

static struct {
    int state;
    int num;
    int idle_frames;
} g_esc = { .state = ESC_NONE };

static void esc_reset(void) {
    g_esc.state = ESC_NONE;
    g_esc.num = 0;
    g_esc.idle_frames = 0;
}

/* ============================================================
 * 小工具
 * ============================================================ */
static const char *state_name(unsigned char s) {
    switch (s) {
    case 0: return "ready";
    case 1: return "run";
    case 2: return "wait";
    case 3: return "sleep";
    case 4: return "zombie";
    case 5: return "pipe";
    case 6: return "pty";
    default:return "?";
    }
}

static const char *class_name(unsigned char c) {
    switch (c) {
    case CLASS_USER:    return "user";
    case CLASS_SERVICE: return "svc";
    case CLASS_KERNEL:  return "kern";
    default:            return "?";
    }
}

static int visible_rows(int height) {
    int body_height = height - HDR_H - ROW_H;
    return body_height > 0 ? body_height / ROW_H : 0;
}

static void ensure_selected_visible(void) {
    int rows = visible_rows(g_wm.ch);
    if (g.count <= 0) {
        g.selected = -1;
        g.scroll = 0;
        return;
    }
    if (g.selected >= g.count) g.selected = g.count - 1;
    if (g.selected < 0) return;
    if (rows <= 0) {
        g.scroll = g.selected;
    } else if (g.selected < g.scroll) {
        g.scroll = g.selected;
    } else if (g.selected >= g.scroll + rows) {
        g.scroll = g.selected - rows + 1;
    }
    if (g.scroll < 0) g.scroll = 0;
    if (g.scroll >= g.count) g.scroll = g.count - 1;
}

static void select_row(int row) {
    if (g.count <= 0) {
        g.selected = -1;
        g.scroll = 0;
        return;
    }
    if (row < 0) row = 0;
    if (row >= g.count) row = g.count - 1;
    g.selected = row;
    ensure_selected_visible();
}

static const char *caps_str(unsigned int caps, char *buf, size_t cap) {
    if (cap < 6) { if (cap) buf[0] = '\0'; return buf; }
    buf[0] = (caps & CAP_KILL_OTHER) ? 'K' : '-';
    buf[1] = (caps & CAP_DISPLAY)    ? 'D' : '-';
    buf[2] = (caps & CAP_MMIO)       ? 'M' : '-';
    buf[3] = (caps & CAP_SPAWN_SYS)  ? 'S' : '-';
    buf[4] = (caps & CAP_RAW_DEV)    ? 'R' : '-';
    buf[5] = '\0';
    return buf;
}

/* ============================================================
 * WM 客户端生命周期
 * ============================================================ */
static void wm_client_cleanup(wm_client_t *c) {
    if (!c) return;
    if (c->inbox_w >= 0) {
        struct wm_destroy_request req;
        memset(&req, 0, sizeof(req));
        req.magic     = WM_MAGIC;
        req.type      = WM_REQ_DESTROY;
        req.owner_pid = (uint32_t)proc_getpid();
        strncpy(req.shm_name, c->shm_name, sizeof(req.shm_name) - 1);
        pipe_write(c->inbox_w, &req, sizeof(req));
        pipe_close(c->inbox_w);
        c->inbox_w = -1;
    }
    if (c->ev_rd >= 0) { pipe_close(c->ev_rd); c->ev_rd = -1; }
    if (c->shm_map) {
        sys_munmap((unsigned int)c->shm_map,
                   shm_total_size(c->cw, c->ch));
        c->shm_map = NULL; c->shm = NULL; c->pixels = NULL;
    }
    if (c->shm_name[0]) { sys_shm_unlink(c->shm_name); c->shm_name[0] = 0; }
    if (c->ev_name[0])  { pipe_unlink(c->ev_name);     c->ev_name[0]  = 0; }
}

static int wm_client_init(wm_client_t *c, int w, int h, const char *title) {
    int pid = proc_getpid();
    /* 限制长度，确保不超过 16 字节 */
    snprintf(c->shm_name, sizeof(c->shm_name), "tm-s-%d-%d", pid, g_shm_seq++);
    snprintf(c->ev_name,  sizeof(c->ev_name),  "tm-e-%d",  pid);

    sys_shm_unlink(c->shm_name);
    pipe_unlink(c->ev_name);

    int shm_size = (int)shm_total_size(w, h);
    c->shm_id = sys_shm_open(c->shm_name, (unsigned)shm_size, 0);
    if (c->shm_id < 0) return -1;

    unsigned int addr = sys_mmap(0, (unsigned)shm_size,
                                 PROT_READ | PROT_WRITE,
                                 MAP_SHARED, c->shm_id, 0);
    if ((int)addr <= 0) { wm_client_cleanup(c); return -1; }

    c->shm_map = (unsigned int *)addr;
    c->shm     = (struct shm_hdr *)addr;
    c->pixels  = (unsigned int *)(addr + SHM_HDR_SIZE);
    c->cw = w; c->ch = h;

    c->shm->counter     = 0;
    c->shm->counter_pad = 0;
    c->shm->cur_x0 = SHM_DIRTY_EMPTY; c->shm->cur_y0 = 0;
    c->shm->cur_x1 = 0;               c->shm->cur_y1 = 0;
    c->shm->pub_x0 = SHM_DIRTY_EMPTY; c->shm->pub_y0 = 0;
    c->shm->pub_x1 = 0;               c->shm->pub_y1 = 0;

    int fds[2];
    if (pipe_named(c->ev_name, fds) < 0) { wm_client_cleanup(c); return -1; }
    c->ev_rd = fds[0];
    pipe_close(fds[1]);

    c->inbox_w = pipe_open(WM_INBOX_NAME, 1);
    if (c->inbox_w < 0) { wm_client_cleanup(c); return -1; }

    struct wm_request req;
    memset(&req, 0, sizeof(req));
    req.magic     = WM_MAGIC;
    req.type      = WM_REQ_CREATE;
    req.kind      = WM_KIND_NORMAL;
    req.w         = (uint32_t)w;
    req.h         = (uint32_t)h;
    req.owner_pid = (uint32_t)pid;
    strncpy(req.shm_name, c->shm_name, sizeof(req.shm_name) - 1);
    strncpy(req.ev_name,  c->ev_name,  sizeof(req.ev_name) - 1);
    strncpy(req.title,    title,       sizeof(req.title) - 1);

    if (pipe_write(c->inbox_w, &req, sizeof(req)) != (int)sizeof(req)) {
        wm_client_cleanup(c);
        return -1;
    }
    return 0;
}

/* ============================================================
 * 脏区发布
 * ============================================================ */
static void mark_dirty(wm_client_t *c, int x0, int y0, int x1, int y1) {
    if (!c->shm) return;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > c->cw) x1 = c->cw;
    if (y1 > c->ch) y1 = c->ch;
    if (x1 <= x0 || y1 <= y0) return;

    struct shm_hdr *h = c->shm;
    if (h->cur_x0 == SHM_DIRTY_EMPTY) {
        h->cur_x0 = (uint32_t)x0; h->cur_y0 = (uint32_t)y0;
        h->cur_x1 = (uint32_t)x1; h->cur_y1 = (uint32_t)y1;
    } else {
        if ((uint32_t)x0 < h->cur_x0) h->cur_x0 = (uint32_t)x0;
        if ((uint32_t)y0 < h->cur_y0) h->cur_y0 = (uint32_t)y0;
        if ((uint32_t)x1 > h->cur_x1) h->cur_x1 = (uint32_t)x1;
        if ((uint32_t)y1 > h->cur_y1) h->cur_y1 = (uint32_t)y1;
    }
}

static void publish_dirty(wm_client_t *c) {
    struct shm_hdr *h = c->shm;
    if (!h) return;
    if (h->pub_x0 != SHM_DIRTY_EMPTY) return;
    if (h->cur_x0 == SHM_DIRTY_EMPTY) return;

    h->pub_x0 = h->cur_x0; h->pub_y0 = h->cur_y0;
    h->pub_x1 = h->cur_x1; h->pub_y1 = h->cur_y1;
    h->cur_x0 = SHM_DIRTY_EMPTY; h->cur_y0 = 0;
    h->cur_x1 = 0;               h->cur_y1 = 0;
    h->counter++;
}

/* ============================================================
 * 图元
 * ============================================================ */
static void draw_fill_rect(wm_client_t *c, int x, int y,
                           int w, int h, unsigned int rgb) {
    int x0 = x, y0 = y, x1 = x + w, y1 = y + h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > c->cw) x1 = c->cw;
    if (y1 > c->ch) y1 = c->ch;
    if (x1 <= x0 || y1 <= y0) return;
    for (int j = y0; j < y1; j++) {
        unsigned int *row = c->pixels + j * c->cw;
        for (int i = x0; i < x1; i++) row[i] = rgb;
    }
    mark_dirty(c, x0, y0, x1, y1);
}

static void draw_text(wm_client_t *c, int x, int y,
                      const char *s, unsigned int rgb) {
    if (!wm_font_loaded() || !s) return;
    int start_x = x;
    while (*s) {
        unsigned char ch = (unsigned char)*s++;
        const uint8_t *gl = wm_font_glyph((int)ch);
        int gw = wm_font_width((int)ch);
        if (!gw) gw = FONT_W;
        if (gl) {
            for (int r = 0; r < FONT_H; r++) {
                for (int j = 0; j < gw; j++) {
                    int bit = (gw == 16)
                        ? (gl[r*2 + (j>>3)] & (0x80 >> (j&7)))
                        : (gl[r] & (0x80 >> j));
                    if (!bit) continue;
                    int px = x + j, py = y + r;
                    if (px >= 0 && px < c->cw && py >= 0 && py < c->ch)
                        c->pixels[py * c->cw + px] = rgb;
                }
            }
        }
        x += gw;
    }
    if (x > start_x) mark_dirty(c, start_x, y, x, y + FONT_H);
}

static void draw_line(wm_client_t *c, int x0, int y0, int x1, int y1,
                      unsigned int rgb) {
    int dx = x1 >= x0 ? x1 - x0 : x0 - x1;
    int sx = x0 < x1 ? 1 : -1;
    int dy = y1 >= y0 ? y0 - y1 : y1 - y0;
    int sy = y0 < y1 ? 1 : -1;
    int error = dx + dy;
    int min_x = x0 < x1 ? x0 : x1;
    int max_x = x0 > x1 ? x0 : x1;
    int min_y = y0 < y1 ? y0 : y1;
    int max_y = y0 > y1 ? y0 : y1;

    for (;;) {
        if (x0 >= 0 && x0 < c->cw && y0 >= 0 && y0 < c->ch)
            c->pixels[y0 * c->cw + x0] = rgb;
        if (x0 == x1 && y0 == y1) break;

        int twice_error = error * 2;
        if (twice_error >= dy) {
            error += dy;
            x0 += sx;
        }
        if (twice_error <= dx) {
            error += dx;
            y0 += sy;
        }
    }

    if (max_x >= 0 && min_x < c->cw && max_y >= 0 && min_y < c->ch) {
        if (min_x < 0) min_x = 0;
        if (min_y < 0) min_y = 0;
        if (max_x >= c->cw) max_x = c->cw - 1;
        if (max_y >= c->ch) max_y = c->ch - 1;
        mark_dirty(c, min_x, min_y, max_x + 1, max_y + 1);
    }
}

static void draw_cpu_graph(wm_client_t *c, int x, int y, int w, int h) {
    if (w < 50 || h < 54) return;

    char value[16];
    snprintf(value, sizeof(value), "%u.%u%%",
             g.system_cpu_permille / 10, g.system_cpu_permille % 10);
    draw_text(c, x, y, value, COLOR_ACCENT);

    int label_w = 28;
    int gx = x + label_w;
    int gy = y + FONT_H + 4;
    int gw = w - label_w - 4;
    int gh = h - FONT_H - 10;
    if (gw < 8 || gh < 8) return;

    draw_fill_rect(c, gx, gy, gw, gh, COLOR_PANEL);
    for (int i = 0; i <= 2; i++) {
        int grid_y = gy + (gh - 1) * i / 2;
        draw_fill_rect(c, gx, grid_y, gw, 1, COLOR_GRID);
    }
    draw_text(c, x, gy - 2, "100", COLOR_MUTED);
    draw_text(c, x, gy + gh / 2 - 2, "50", COLOR_MUTED);
    draw_text(c, x, gy + gh - FONT_H, "0", COLOR_MUTED);

    int count = g.cpu_history_count;
    if (count > CPU_HISTORY) count = CPU_HISTORY;
    if (count <= 0) return;

    int first = g.cpu_history_next - count;
    while (first < 0) first += CPU_HISTORY;

    int previous_x = gx;
    int previous_y = gy + gh - 1;
    for (int i = 0; i < count; i++) {
        int sample = (first + i) % CPU_HISTORY;
        int point_x = gx;
        if (count > 1)
            point_x += (gw - 1) * i / (count - 1);
        int point_y = gy + gh - 1 -
            (gh - 1) * g.cpu_history[sample] / 1000;
        if (i > 0)
            draw_line(c, previous_x, previous_y, point_x, point_y,
                      COLOR_ACCENT);
        else
            draw_line(c, point_x, point_y, point_x, point_y, COLOR_ACCENT);
        previous_x = point_x;
        previous_y = point_y;
    }
}

/* ============================================================
 * 数据层
 * ============================================================ */
static int refresh_procs(void) {
    struct proc_info previous_rows[MAX_PROCS];
    struct proc_stats previous_stats[MAX_PROCS];
    uint8_t previous_valid[MAX_PROCS];
    int previous_count = g.count;
    int previous_selected = g.selected;
    int selected_pid_valid = g.selected >= 0 && g.selected < g.count;
    uint32_t selected_pid = selected_pid_valid ? g.row[g.selected].pid : 0;

    memcpy(previous_rows, g.row, sizeof(previous_rows));
    memcpy(previous_stats, g.stats, sizeof(previous_stats));
    memcpy(previous_valid, g.stats_valid, sizeof(previous_valid));

    unsigned int pids[MAX_PROCS];
    int n = proc_list(pids, MAX_PROCS);
    if (n < 0) {
        snprintf(g.status, sizeof(g.status), "proc_list failed (%d)", n);
        return -1;
    }
    if (n > MAX_PROCS) n = MAX_PROCS;

    for (int i = 1; i < n; i++) {
        unsigned int pid = pids[i];
        int j = i;
        while (j > 0 && pids[j - 1] > pid) {
            pids[j] = pids[j - 1];
            j--;
        }
        pids[j] = pid;
    }

    int out = 0;
    int first_error = 0;
    uint64_t total_cpu_used = 0;
    uint64_t latest_sample_ticks = g.last_sample_ticks;
    for (int i = 0; i < n && out < MAX_PROCS; i++) {
        struct proc_info info;
        int query_result = proc_query(pids[i], &info);
        if (query_result < 0) {
            if (query_result != ENOENT && !first_error)
                first_error = query_result;
            continue;
        }

        struct proc_stats stats;
        int stats_result = proc_stats_query(pids[i], &stats);
        if (stats_result == ENOENT) continue;

        g.row[out] = info;
        g.stats_valid[out] = stats_result == 0;
        g.cpu_permille[out] = 0;
        memset(&g.stats[out], 0, sizeof(g.stats[out]));

        if (stats_result == 0) {
            g.stats[out] = stats;
            if (stats.sample_ticks > latest_sample_ticks)
                latest_sample_ticks = stats.sample_ticks;
            for (int j = 0; j < previous_count; j++) {
                if (previous_rows[j].pid != info.pid || !previous_valid[j])
                    continue;
                uint64_t elapsed = stats.sample_ticks - previous_stats[j].sample_ticks;
                if (stats.sample_ticks > previous_stats[j].sample_ticks &&
                    stats.cpu_ticks >= previous_stats[j].cpu_ticks && elapsed) {
                    uint64_t used = stats.cpu_ticks - previous_stats[j].cpu_ticks;
                    uint64_t permille = used >= elapsed ? 1000 : used * 1000 / elapsed;
                    if (permille > 1000) permille = 1000;
                    g.cpu_permille[out] = (uint16_t)permille;
                    if (strcmp(info.image, "IDLE") != 0 &&
                        strcmp(info.image, "idle") != 0)
                        total_cpu_used += used;
                }
                break;
            }
        } else if (!first_error) {
            first_error = stats_result;
        }
        out++;
    }

    if (!first_error && latest_sample_ticks > g.last_sample_ticks) {
        uint64_t elapsed = latest_sample_ticks - g.last_sample_ticks;
        uint64_t permille = total_cpu_used >= elapsed
            ? 1000 : total_cpu_used * 1000 / elapsed;
        if (permille > 1000) permille = 1000;
        g.system_cpu_permille = (uint16_t)permille;
        g.cpu_history[g.cpu_history_next] = g.system_cpu_permille;
        g.cpu_history_next = (g.cpu_history_next + 1) % CPU_HISTORY;
        if (g.cpu_history_count < CPU_HISTORY) g.cpu_history_count++;
        g.last_sample_ticks = latest_sample_ticks;
    }

    g.count = out;
    g.selected = -1;
    if (selected_pid_valid) {
        for (int i = 0; i < g.count; i++) {
            if (g.row[i].pid == selected_pid) {
                g.selected = i;
                break;
            }
        }
    }
    if (g.selected < 0 && g.count > 0) {
        if (previous_selected < 0) previous_selected = 0;
        select_row(previous_selected);
    } else {
        ensure_selected_visible();
    }

    if (first_error) {
        snprintf(g.status, sizeof(g.status), "process stats failed (%d)", first_error);
    } else {
        snprintf(g.status, sizeof(g.status),
                 "Processes: %d | P processes | V performance | K end task | R refresh | Q quit",
                 g.count);
    }
    return first_error ? -1 : 0;
}

static int kill_selected(void) {
    if (g.selected < 0 || g.selected >= g.count) return -1;
    struct proc_info *p = &g.row[g.selected];
    if ((int)p->pid == proc_getpid()) {
        wm_client_cleanup(&g_wm);
        proc_exit(128 + SIGKILL);
    }
    int h = proc_open(p->pid, PROC_TERMINATE);
    if (h < 0) {
        snprintf(g.status, sizeof(g.status), "proc_open failed (%d)", h);
        return -1;
    }

    unsigned int pid = p->pid;
    int kill_result = proc_kill(h, SIGKILL);
    int close_result = proc_close(h);
    int refresh_result = refresh_procs();
    char refresh_error[sizeof(g.status)];
    refresh_error[0] = '\0';
    if (refresh_result < 0)
        snprintf(refresh_error, sizeof(refresh_error), "%s", g.status);

    if (kill_result < 0) {
        if (close_result < 0 && refresh_error[0])
            snprintf(g.status, sizeof(g.status),
                     "kill PID %u failed (%d); close failed (%d); %.48s",
                     pid, kill_result, close_result, refresh_error);
        else if (close_result < 0)
            snprintf(g.status, sizeof(g.status),
                     "kill PID %u failed (%d); close failed (%d)",
                     pid, kill_result, close_result);
        else if (refresh_error[0])
            snprintf(g.status, sizeof(g.status),
                     "kill PID %u failed (%d); %.64s",
                     pid, kill_result, refresh_error);
        else
            snprintf(g.status, sizeof(g.status), "kill PID %u failed (%d)",
                     pid, kill_result);
        return -1;
    }
    if (close_result < 0 && refresh_error[0]) {
        snprintf(g.status, sizeof(g.status),
                 "ended PID %u; close failed (%d); %.48s",
                 pid, close_result, refresh_error);
        return -1;
    }
    if (close_result < 0) {
        snprintf(g.status, sizeof(g.status),
                 "ended PID %u; handle close failed (%d)", pid, close_result);
        return -1;
    }
    if (refresh_error[0]) {
        snprintf(g.status, sizeof(g.status), "Ended PID %u; %.76s",
                 pid, refresh_error);
        return 0;
    }
    snprintf(g.status, sizeof(g.status), "Ended process %u", pid);
    return 0;
}

/* ============================================================
 * 渲染
 * ============================================================ */
static int hit_row(int my) {
    int rows = visible_rows(g_wm.ch);
    if (my < HDR_H || rows <= 0) return -1;
    int view_idx = (my - HDR_H) / ROW_H;
    if (view_idx >= rows) return -1;
    int idx = g.scroll + view_idx;
    if (idx < 0 || idx >= g.count) return -1;
    return idx;
}

static void render(wm_client_t *c) {
    if (!c->pixels) return;

    draw_fill_rect(c, 0, 0, c->cw, c->ch, COLOR_BG);
    draw_fill_rect(c, 0, 0, SIDEBAR_W, c->ch - ROW_H, COLOR_SIDEBAR);
    draw_fill_rect(c, SIDEBAR_W - 1, 0, 1, c->ch - ROW_H, COLOR_GRID);

    draw_text(c, 16, 16, "HELIUM OS", COLOR_WHITE);
    draw_text(c, 16, 36, "TASK MANAGER", COLOR_MUTED);
    if (g.page == PAGE_PROCESSES)
        draw_fill_rect(c, 10, 58, SIDEBAR_W - 20, 32, COLOR_SIDEBAR_HI);
    draw_text(c, 22, 66, "01", COLOR_ACCENT);
    draw_text(c, 52, 66, "Processes", COLOR_FG_BOLD);
    if (g.page == PAGE_PERFORMANCE)
        draw_fill_rect(c, 10, 96, SIDEBAR_W - 20, 32, COLOR_SIDEBAR_HI);
    draw_text(c, 22, 104, "02", COLOR_ACCENT);
    draw_text(c, 52, 104, "Performance", COLOR_FG_BOLD);

    draw_text(c, 16, 148, "CPU UTILIZATION", COLOR_MUTED);
    draw_cpu_graph(c, 14, 172, SIDEBAR_W - 28, 132);
    char line[64];
    snprintf(line, sizeof(line), "%d processes", g.count);
    draw_text(c, 16, 322, line, COLOR_MUTED);
    draw_text(c, 16, 344, "Refresh: 1 second", COLOR_MUTED);

    if (g.page == PAGE_PROCESSES) {
        draw_fill_rect(c, SIDEBAR_W, 0, c->cw - SIDEBAR_W,
                       HDR_H, COLOR_HEADER);
        draw_text(c, SIDEBAR_W + COL_PID,   8, "PID",   COLOR_WHITE);
        draw_text(c, SIDEBAR_W + COL_PPID,  8, "PPID",  COLOR_WHITE);
        draw_text(c, SIDEBAR_W + COL_CLASS, 8, "CLASS", COLOR_WHITE);
        draw_text(c, SIDEBAR_W + COL_STATE, 8, "ST",    COLOR_WHITE);
        draw_text(c, SIDEBAR_W + COL_CAPS,  8, "CAPS",  COLOR_WHITE);
        draw_text(c, SIDEBAR_W + COL_CPU,   8, "CPU%",  COLOR_WHITE);
        draw_text(c, SIDEBAR_W + COL_MEM,   8, "MEM",   COLOR_WHITE);
        draw_text(c, SIDEBAR_W + COL_IMAGE, 8, "IMAGE", COLOR_WHITE);

        ensure_selected_visible();
        int rows = visible_rows(c->ch);
        int end = g.scroll + rows;
        if (end > g.count) end = g.count;
        for (int i = g.scroll; i < end; i++) {
            int y = HDR_H + (i - g.scroll) * ROW_H;
            struct proc_info *p = &g.row[i];

            if (i == g.selected)
                draw_fill_rect(c, SIDEBAR_W, y, c->cw - SIDEBAR_W,
                               ROW_H, COLOR_SELECTED);

            snprintf(line, sizeof(line), "%u", p->pid);
            draw_text(c, SIDEBAR_W + COL_PID, y + 3, line, COLOR_FG);

            snprintf(line, sizeof(line), "%u", p->creator_pid);
            draw_text(c, SIDEBAR_W + COL_PPID, y + 3, line, COLOR_FG);

            draw_text(c, SIDEBAR_W + COL_CLASS, y + 3,
                      class_name(p->class), COLOR_FG);
            draw_text(c, SIDEBAR_W + COL_STATE, y + 3,
                      state_name(p->state), COLOR_FG);

            char caps[8];
            caps_str(p->caps, caps, sizeof(caps));
            draw_text(c, SIDEBAR_W + COL_CAPS, y + 3, caps, COLOR_FG);

            if (g.stats_valid[i]) {
                snprintf(line, sizeof(line), "%u.%u%%",
                         g.cpu_permille[i] / 10, g.cpu_permille[i] % 10);
                draw_text(c, SIDEBAR_W + COL_CPU, y + 3, line, COLOR_FG);
                if (g.stats[i].memory_complete) {
                    snprintf(line, sizeof(line), "%uK",
                             g.stats[i].resident_pages * 4);
                } else {
                    line[0] = '?';
                    line[1] = '\0';
                }
                draw_text(c, SIDEBAR_W + COL_MEM, y + 3, line, COLOR_FG);
            } else {
                draw_text(c, SIDEBAR_W + COL_CPU, y + 3, "--", COLOR_FG);
                draw_text(c, SIDEBAR_W + COL_MEM, y + 3, "--", COLOR_FG);
            }

            draw_text(c, SIDEBAR_W + COL_IMAGE, y + 3,
                      p->image, COLOR_FG_BOLD);
        }
    } else {
        draw_text(c, SIDEBAR_W + 24, 34, "CPU performance", COLOR_WHITE);
        draw_text(c, SIDEBAR_W + 24, 58,
                  "System utilization - recent samples", COLOR_MUTED);
        draw_cpu_graph(c, SIDEBAR_W + 24, 88,
                       c->cw - SIDEBAR_W - 48, c->ch - 148);
        draw_text(c, SIDEBAR_W + 24, c->ch - ROW_H - 28,
                  "Each point is sampled once per refresh interval.",
                  COLOR_MUTED);
    }

    /* 把状态栏固定在窗口最底部 */
    draw_fill_rect(c, 0, c->ch - ROW_H, c->cw, ROW_H, COLOR_HEADER);
    draw_text(c, 8, c->ch - ROW_H + 3, g.status, COLOR_STATUS);
}

/* ============================================================
 * 窗口大小改变处理
 * ============================================================ */
static void handle_resize(uint32_t new_cw, uint32_t new_ch) {
    if (g_wm.inbox_w < 0) return;
    if (new_cw == 0 || new_ch == 0 || new_cw > 2048 || new_ch > 1536) return;
    if (new_cw == (uint32_t)g_wm.cw && new_ch == (uint32_t)g_wm.ch) return;

    char new_shm_name[16];
    snprintf(new_shm_name, sizeof(new_shm_name), "tm-s-%d-%d",
             proc_getpid(), g_shm_seq++);

    int shm_size = (int)shm_total_size(new_cw, new_ch);
    sys_shm_unlink(new_shm_name);
    int new_shm_id = sys_shm_open(new_shm_name, (unsigned)shm_size, 0);
    if (new_shm_id < 0) return;

    unsigned int new_addr = sys_mmap(0, (unsigned)shm_size,
                                     PROT_READ | PROT_WRITE,
                                     MAP_SHARED, new_shm_id, 0);
    if ((int)new_addr <= 0) {
        sys_shm_unlink(new_shm_name);
        return;
    }

    struct wm_resize_request req;
    memset(&req, 0, sizeof(req));
    req.magic     = WM_MAGIC;
    req.type      = WM_REQ_RESIZE;
    req.owner_pid = (uint32_t)proc_getpid();
    strncpy(req.old_shm, g_wm.shm_name, sizeof(req.old_shm) - 1);
    strncpy(req.new_shm, new_shm_name, sizeof(req.new_shm) - 1);
    req.new_w = new_cw;
    req.new_h = new_ch;

    if (pipe_write(g_wm.inbox_w, &req, sizeof(req)) != (int)sizeof(req)) {
        sys_munmap(new_addr, (unsigned)shm_size);
        sys_shm_unlink(new_shm_name);
        return;
    }

    /* 清理旧的 */
    if (g_wm.shm_map) {
        sys_munmap((unsigned int)g_wm.shm_map, shm_total_size(g_wm.cw, g_wm.ch));
    }
    sys_shm_unlink(g_wm.shm_name);

    /* 切换到新缓冲 */
    strncpy(g_wm.shm_name, new_shm_name, sizeof(g_wm.shm_name) - 1);
    g_wm.shm_id = new_shm_id;
    g_wm.shm_map = (unsigned int *)new_addr;
    g_wm.shm = (struct shm_hdr *)new_addr;
    g_wm.pixels = (unsigned int *)(new_addr + SHM_HDR_SIZE);
    g_wm.cw = (int)new_cw;
    g_wm.ch = (int)new_ch;

    /* 初始化新的共享内存头部 */
    g_wm.shm->counter = 0;
    g_wm.shm->counter_pad = 0;
    g_wm.shm->cur_x0 = SHM_DIRTY_EMPTY; g_wm.shm->cur_y0 = 0;
    g_wm.shm->cur_x1 = 0;               g_wm.shm->cur_y1 = 0;
    g_wm.shm->pub_x0 = SHM_DIRTY_EMPTY; g_wm.shm->pub_y0 = 0;
    g_wm.shm->pub_x1 = 0;               g_wm.shm->pub_y1 = 0;

    /* 按照新尺寸重新绘制并发布 */
    render(&g_wm);
    publish_dirty(&g_wm);
}

/* ============================================================
 * 键盘
 * ============================================================ */
static int dispatch_plain_key(uint8_t b, int *redraw) {
    switch (b) {
    case 'q': case 'Q':
        return -1;
    case 'p': case 'P':
        if (g.page != PAGE_PROCESSES) {
            g.page = PAGE_PROCESSES;
            *redraw = 1;
        }
        return 0;
    case 'v': case 'V':
        if (g.page != PAGE_PERFORMANCE) {
            g.page = PAGE_PERFORMANCE;
            *redraw = 1;
        }
        return 0;
    case 'k': case 'K':
    case 'x': case 'X':
        kill_selected(); *redraw = 1; return 0;
    case 'r': case 'R':
        refresh_procs(); *redraw = 1; return 0;
    default:
        return 0;
    }
}

static int dispatch_csi_final(char b, int *redraw) {
    switch (b) {
    case 'A':
        if (g.selected > 0) {
            select_row(g.selected - 1);
            *redraw = 1;
        }
        return 0;
    case 'B':
        if (g.selected + 1 < g.count) {
            select_row(g.selected + 1);
            *redraw = 1;
        }
        return 0;
    case 'H':
        if (g.selected != (g.count ? 0 : -1)) {
            select_row(0);
            *redraw = 1;
        }
        return 0;
    case 'F':
        if (g.selected != g.count - 1) {
            select_row(g.count - 1);
            *redraw = 1;
        }
        return 0;
    case 'C': case 'D':
    default:
        return 0;
    }
}

static int dispatch_csi_tilde(int num, int *redraw) {
    int page = visible_rows(g_wm.ch) - 1;
    if (page < 1) page = 1;
    switch (num) {
    case 5:
        if (g.selected > 0) {
            select_row(g.selected - page);
            *redraw = 1;
        }
        return 0;
    case 6:
        if (g.count > 0) {
            select_row(g.selected < 0 ? 0 : g.selected + page);
            *redraw = 1;
        }
        return 0;
    case 3:
    default:
        return 0;
    }
}

static int feed_key_byte(uint8_t b, int *redraw) {
    *redraw = 0;
    switch (g_esc.state) {
    case ESC_NONE:
        if (b == 0x1B) {
            g_esc.state = ESC_WAIT;
            g_esc.idle_frames = 0;
            return 0;
        }
        return dispatch_plain_key(b, redraw);
    case ESC_WAIT:
        if (b == '[') {
            g_esc.state = ESC_CSI;
            g_esc.idle_frames = 0;
            return 0;
        }
        esc_reset();
        return -1;
    case ESC_CSI:
        if (b >= '0' && b <= '9') {
            g_esc.num = b - '0';
            g_esc.state = ESC_CSI_NUM;
            g_esc.idle_frames = 0;
            return 0;
        }
        g_esc.state = ESC_NONE;
        g_esc.idle_frames = 0;
        return dispatch_csi_final((char)b, redraw);
    case ESC_CSI_NUM:
        if (b >= '0' && b <= '9') {
            g_esc.num = g_esc.num * 10 + (b - '0');
            g_esc.idle_frames = 0;
            return 0;
        }
        if (b == '~') {
            int n = g_esc.num;
            esc_reset();
            return dispatch_csi_tilde(n, redraw);
        }
        esc_reset();
        return 0;
    }
    return 0;
}

static int esc_tick(void) {
    if (g_esc.state == ESC_NONE) return 0;
    if (++g_esc.idle_frames < ESC_TIMEOUT_FRAMES) return 0;

    int was_wait = (g_esc.state == ESC_WAIT);
    esc_reset();
    return was_wait ? -1 : 0;
}

/* ============================================================
 * 鼠标
 * ============================================================ */
static int handle_mouse_event(const struct wm_event *ev) {
    int redraw = 0;
    if (ev->type == WM_EV_MOUSE_DOWN) {
        if (ev->code & WM_BTN_LEFT) {
            if (ev->x >= 0 && ev->x < SIDEBAR_W) {
                if (ev->y >= 58 && ev->y < 90 &&
                    g.page != PAGE_PROCESSES) {
                    g.page = PAGE_PROCESSES;
                    redraw = 1;
                } else if (ev->y >= 96 && ev->y < 128 &&
                           g.page != PAGE_PERFORMANCE) {
                    g.page = PAGE_PERFORMANCE;
                    redraw = 1;
                }
                return redraw;
            }
            int r = hit_row(ev->y);
            if (r >= 0 && r != g.selected) {
                select_row(r);
                redraw = 1;
            }
        }
        if (ev->code & WM_BTN_RIGHT) {
            int r = ev->x >= SIDEBAR_W ? hit_row(ev->y) : -1;
            if (r >= 0) {
                select_row(r);
                kill_selected();
                redraw = 1;
            }
        }
    } else if (ev->type == WM_EV_WHEEL) {
        if (ev->x < SIDEBAR_W) return 0;
        if ((int)ev->code > 0 && g.selected > 0) {
            select_row(g.selected - 1); redraw = 1;
        } else if ((int)ev->code < 0 && g.selected + 1 < g.count) {
            select_row(g.selected + 1); redraw = 1;
        }
    }
    return redraw;
}

/* ============================================================
 * 控制台 fallback
 * ============================================================ */
static void console_fallback(void) {
    unsigned int pids[MAX_PROCS];
    int n = proc_list(pids, MAX_PROCS);
    if (n <= 0) {
        fprintf(stderr, "taskmgr: proc_list failed\n");
        return;
    }
    printf("%-6s %-6s %-5s %-3s %-6s %s\n",
           "PID", "PPID", "CLASS", "ST", "CAPS", "IMAGE");
    char caps[8];
    for (int i = 0; i < n; i++) {
        struct proc_info p;
        if (proc_query(pids[i], &p) != 0) continue;
        caps_str(p.caps, caps, sizeof(caps));
        printf("%-6u %-6u %-5s %-3s %-6s %s\n",
               p.pid, p.creator_pid,
               class_name(p.class), state_name(p.state),
               caps, p.image);
    }
    fflush(stdout);
}

/* ============================================================
 * 主流程
 * ============================================================ */
int main(void) {
    wm_font_load();

    if (wm_client_init(&g_wm, WIN_W, WIN_H, "Task Manager") < 0) {
        fprintf(stderr, "taskmgr: no WM, using console fallback\n");
        console_fallback();
        return 0;
    }

    /* 先画一次空白状态，确保窗口不会长期黑屏 */
    g.count = 0;
    g.selected = -1;
    snprintf(g.status, sizeof(g.status), "Loading...");
    render(&g_wm);
    publish_dirty(&g_wm);

    refresh_procs();
    render(&g_wm);
    publish_dirty(&g_wm);

    int frame = 0;
    while (!g.quitting) {
        struct wm_event ev;
        while (g_wm.ev_rd >= 0 &&
               pipe_avail(g_wm.ev_rd) >= (int)sizeof(ev)) {
            int got = pipe_read(g_wm.ev_rd, &ev, sizeof(ev));
            if (got != (int)sizeof(ev)) break;

            switch (ev.type) {
            case WM_EV_KEY: {
                int redraw = 0;
                int r = feed_key_byte((uint8_t)ev.code, &redraw);
                if (r < 0) { g.quitting = 1; break; }
                if (redraw) render(&g_wm);
                break;
            }
            case WM_EV_RESIZE:
                /* 响应窗口大小改变，解除黑屏 */
                handle_resize(ev.code, ev.extra);
                break;
            case WM_EV_MOUSE_DOWN:
            case WM_EV_WHEEL:
                if (handle_mouse_event(&ev)) render(&g_wm);
                break;
            case WM_EV_CLOSE_REQUEST:
                g.quitting = 1;
                break;
            default:
                break;
            }
            if (g.quitting) break;
        }
        if (g.quitting) break;

        if (esc_tick() < 0) {
            g.quitting = 1;
            break;
        }

        if (++frame >= REFRESH_FRAMES) {
            frame = 0;
            refresh_procs();
            render(&g_wm);
        }

        publish_dirty(&g_wm);
        sys_sleep_ms(FRAME_MS);
    }

    wm_client_cleanup(&g_wm);
    return 0;
}