/*
 * taskmgr.c —— HeliumOS 图形任务管理器
 *
 * 界面按 Windows 11 任务管理器（深色主题）重做：
 *   - 左侧导航栏（汉堡键可折叠）：进程 / 性能 / 应用历史记录 /
 *     启动应用 / 用户 / 详细信息 / 服务 / 设置
 *   - 顶部搜索框、页面标题栏与右侧操作按钮
 *   - 进程页：应用 / 后台进程 / 系统进程 分组，后台与系统进程可展开，
 *     CPU / 内存 / 磁盘 三列右对齐并带热力底色；顶部可按名称过滤
 *   - 性能页：左侧分类卡片（CPU / 内存 / 磁盘），右侧大图表 + 统计信息
 *   - 应用历史记录 / 用户 / 详细信息 / 服务 / 设置页
 *
 * 说明：
 *   - GPU、网络相关页面按需求未实现。磁盘 I/O、网络速率内核没有
 *     提供统计接口，对应列固定显示 0。
 *   - 物理内存总量内核未暴露接口，默认按 makefile 中 QEMU 的
 *     -m 1024 取值，可用环境变量 MEM_TOTAL_MB 覆盖。
 *   - 字体为 8x16 点阵（CJK 16x16），因此行高与列宽比 Windows 略大。
 *   - WM 的标题栏由 wm.c 绘制，任务管理器无法占用，所以搜索框放在
 *     客户区顶部单独一条，其余布局与 Windows 11 保持一致。
 */

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <signal.h>

#include "syscall.h"
#include "wm_proto.h"
#include "wm_theme.h"
#include "wm_font.h"
#include "unicode_font.h"
#include "shm_layout.h"

/* ============================================================
 * 配置
 * ============================================================ */
#define WIN_W_DEF      1000
#define WIN_H_DEF      690
#define WIN_W_MIN      820
#define WIN_H_MIN      520

#define TOPBAR_H       38          /* 搜索框条 */
#define HEADER_H       42          /* 页面标题 + 操作按钮 */
#define COLHDR_H       44          /* 列标题（含两行总计） */
#define ROW_H          24
#define GROUP_H        26
#define NAV_ITEM_H     36
#define NAV_ITEM_GAP   4
#define SIDEBAR_FULL   200
#define SIDEBAR_MINI   56

#define MAX_PROCS      128
#define MAX_HISTORY    64
#define CPU_HISTORY    60
#define MAX_EXPANDED   48

#define FRAME_MS       16
#define REFRESH_MS_DEF 1000
#define ESC_TIMEOUT_FRAMES 3

/* ============================================================
 * 页面
 * ============================================================ */
enum {
    PAGE_PROCESSES,
    PAGE_PERFORMANCE,
    PAGE_HISTORY,
    PAGE_STARTUP,
    PAGE_USERS,
    PAGE_DETAILS,
    PAGE_SERVICES,
    PAGE_SETTINGS,
    PAGE_COUNT
};

/* ============================================================
 * 配色（Windows 11 深色）
 * ============================================================ */
#define C_BG          0x202020
#define C_SIDEBAR     0x1B1B1B
#define C_LINE        0x2F2F2F
#define C_LINE_SOFT   0x292929
#define C_NAV_SEL     0x2D2D2D
#define C_CARD        0x2A2A2A
#define C_CARD_LINE   0x353535
#define C_ROW_SEL     0x333333
#define C_TEXT        0xFFFFFF
#define C_TEXT2       0xC2C2C2
#define C_TEXT3       0x9A9A9A
#define C_DISABLED    0x5E5E5E
#define C_ACCENT      0x4CC2FF
#define C_ACCENT_DARK 0x1F4E63
#define C_HEAT_BLUE   0x2F7FA8
#define C_GRAPH_BG    0x1B1B1B
#define C_GRAPH_GRID  0x2C2C2C
#define C_GRAPH_LINE  0x4CC2FF
#define C_GRAPH_FILL  0x1C4658
#define C_GRAPH_GREEN 0x6CD97E
#define C_GRAPH_GFILL 0x1E4026
#define C_TOAST       0x2D2D2D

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
    .cw = WIN_W_DEF, .ch = WIN_H_DEF,
};

/* ============================================================
 * 进程数据
 * ============================================================ */
struct proc_row {
    struct proc_info info;
    uint16_t         cpu_permille;
    uint32_t         mem_kb;
    uint8_t          has_stats;
    int16_t          parent;
    int16_t          first_child;
    int16_t          next_sibling;
    uint8_t          group;        /* 0 应用 1 后台 2 系统 */
    uint8_t          has_children;
    /* 线程组：组长挂 first_thread 链表；线程行只属于组长。 */
    int16_t          leader;
    int16_t          first_thread;
    int16_t          next_thread;
    int16_t          thread_count;
    uint8_t          is_thread;
};

struct prev_stat {
    uint32_t pid;
    uint64_t cpu_ticks;
    uint64_t sample_ticks;
    uint8_t  valid;
};

struct hist_entry {
    char     image[32];
    uint64_t cpu_ms;
    uint32_t net_bytes;
    uint32_t notif;
};

/* 视图行：进程行或分组标题行 */
struct view_row {
    int16_t proc;       /* 进程索引，-1 表示分组标题 */
    int16_t group;      /* 分组标题的分组号 */
    uint8_t depth;
    uint8_t header;
};

static struct proc_row   g_proc[MAX_PROCS];
static int               g_proc_count;     /* 含线程的全部任务 */
static int               g_leader_count;   /* 进程（线程组组长）数量 */
static int16_t           g_order[MAX_PROCS];          /* 全部进程按名称排序 */
static int16_t           g_roots[3][MAX_PROCS];
static int               g_root_count[3];
static struct prev_stat  g_prev[MAX_PROCS];
static struct prev_stat  g_new_prev[MAX_PROCS];
static int               g_prev_count;

static struct view_row   g_view[MAX_PROCS + 8];
static int               g_view_count;

static struct hist_entry g_hist[MAX_HISTORY];
static int               g_hist_count;

static uint32_t g_expanded[MAX_EXPANDED];
static int      g_expanded_count;

static uint32_t g_selected_pid;
static uint16_t g_selected_uid;
static uint32_t g_user_expanded[16];
static int      g_user_expanded_count;
static int      g_scroll;

/* 进程页列宽（可拖动表头分隔线调整） */
static int g_col_name_w;          /* 0 = 自适应 */
static int g_col_state_w = 84;
static int g_col_cpu_w   = 88;
static int g_col_mem_w   = 108;
static int g_drag_col = -1;
static int g_drag_start_x;
static int g_drag_start_w;

/* 右键上下文菜单 */
enum {
    CTX_EXPAND, CTX_SWITCH, CTX_END, CTX_RESOURCE, CTX_FEEDBACK,
    CTX_EFFICIENCY, CTX_DEBUG, CTX_DUMP, CTX_DETAILS, CTX_LOCATION,
    CTX_SEARCH, CTX_PROPERTIES, CTX_DISCONNECT, CTX_MANAGE
};
struct ctx_menu {
    int      open;
    int      x, y, w, h;
    int      kind;          /* 0 进程 / 1 线程 / 2 用户 */
    uint32_t pid;
    uint16_t uid;
    int      count;
    int      items[12];
    int      enabled[12];
    char     labels[12][40];
};
static struct ctx_menu g_ctx;

/* “运行新任务”对话框（以当前用户身份运行） */
static struct {
    int  active;
    int  len;
    char text[128];
} g_run;

static uint16_t g_cpu_hist[CPU_HISTORY];
static uint16_t g_mem_hist[CPU_HISTORY];
static uint16_t g_disk_hist[CPU_HISTORY];
static int      g_sample_count, g_hist_next;

static uint16_t g_sys_cpu_permille;
static uint64_t g_last_sample_ticks;
static uint64_t g_uptime_ms;
static uint32_t g_mem_used_kb;
static uint32_t g_mem_max_kb;
static uint32_t g_mem_total_kb = 1024u * 1024u;

/* CPU 信息（CPUID 探测） */
static char     g_cpu_brand[52];
static uint32_t g_cpu_logical = 1;
static uint32_t g_cpu_cores = 1;
static uint32_t g_cpu_base_mhz;
static uint32_t g_cpu_speed_x100;      /* 实测 GHz * 100 */
static uint64_t g_tsc_hz;              /* 实测 TSC 频率，用于计时 */
static uint32_t g_cpu_l1_kb, g_cpu_l2_kb, g_cpu_l3_kb;
static int      g_cpu_virt;

/* 当前用户 */
static char g_user[32] = "user";
static uint16_t g_uid;

/* ============================================================
 * 界面状态
 * ============================================================ */
static struct {
    int  sidebar_full;
    int  page;
    int  perf_kind;          /* 0 CPU 1 内存 2 磁盘 */
    int  search_active;
    char search[40];
    int  search_len;
    int  refresh_ms;
    int  default_page;
    int  opt_topmost;
    int  opt_min_on_use;
    int  opt_hide_min;
    int  opt_full_name;
    int  opt_all_history;
    int  quit;
} ui = {
    .sidebar_full = 1,
    .page = PAGE_PROCESSES,
    .refresh_ms = REFRESH_MS_DEF,
    .default_page = PAGE_PROCESSES,
    .opt_min_on_use = 1,
    .opt_all_history = 1,
};

/* 顶部提示（结束任务结果等） */
static char g_toast[96];
static int  g_toast_ticks;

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
static int is_idle_image(const char *s) {
    return strcasecmp(s, "IDLE") == 0;
}

static int ci_contains(const char *hay, const char *needle) {
    if (!needle[0]) return 1;
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] &&
               ((p[i] >= 'A' && p[i] <= 'Z') ? p[i] + 32 : p[i]) ==
               ((needle[i] >= 'A' && needle[i] <= 'Z') ? needle[i] + 32 : needle[i]))
            i++;
        if (i == nl) return 1;
    }
    return 0;
}

static int sidebar_w(void) {
    return ui.sidebar_full ? SIDEBAR_FULL : SIDEBAR_MINI;
}

static const char *page_title(int p) {
    switch (p) {
    case PAGE_PROCESSES:   return "进程";
    case PAGE_PERFORMANCE: return "性能";
    case PAGE_HISTORY:     return "应用历史记录";
    case PAGE_STARTUP:     return "启动应用";
    case PAGE_USERS:       return "用户";
    case PAGE_DETAILS:     return "详细信息";
    case PAGE_SERVICES:    return "服务";
    case PAGE_SETTINGS:    return "设置";
    default:               return "";
    }
}

/* 下拉框里用的短名称，避免超出控件宽度 */
static const char *page_short_title(int p) {
    return p == PAGE_HISTORY ? "历史记录" : page_title(p);
}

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

static const char *state_cn(unsigned char s) {
    switch (s) {
    case 0: case 1: case 5: case 6: return "正在运行";
    case 2: case 3: return "正在等待";
    case 4: return "已挂起";
    default: return "正在运行";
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

static void fmt_grouped(char *out, size_t cap, unsigned long v) {
    char tmp[24];
    int n = snprintf(tmp, sizeof(tmp), "%lu", v);
    if (n <= 0) { if (cap) out[0] = 0; return; }
    int commas = (n - 1) / 3;
    int total = n + commas;
    if ((size_t)total + 1 > cap) {
        snprintf(out, cap, "%s", tmp);
        return;
    }
    int src = n - 1, dst = total - 1;
    out[dst + 1] = 0;
    int cnt = 0;
    while (src >= 0) {
        out[dst--] = tmp[src--];
        if (++cnt == 3 && src >= 0) { out[dst--] = ','; cnt = 0; }
    }
}

static void fmt_pct(char *b, size_t n, unsigned permille) {
    if (permille == 0) snprintf(b, n, "0%%");
    else if (permille % 10 == 0) snprintf(b, n, "%u%%", permille / 10);
    else snprintf(b, n, "%u.%u%%", permille / 10, permille % 10);
}

static void fmt_mb(char *b, size_t n, uint32_t kb) {
    if (kb == 0) { snprintf(b, n, "0 MB"); return; }
    unsigned long tenths = (unsigned long)kb * 10u / 1024u;
    if (tenths == 0) tenths = 1;
    char whole[24];
    fmt_grouped(whole, sizeof(whole), tenths / 10);
    if (tenths % 10 == 0) snprintf(b, n, "%s MB", whole);
    else snprintf(b, n, "%s.%lu MB", whole, tenths % 10);
}

static void fmt_gb_or_mb(char *b, size_t n, uint32_t kb) {
    if (kb >= 1024u * 1024u) {
        unsigned long tenths = (unsigned long)kb * 10u / (1024u * 1024u);
        snprintf(b, n, "%lu.%lu GB", tenths / 10, tenths % 10);
    } else {
        fmt_mb(b, n, kb);
    }
}

static void fmt_uptime(char *b, size_t n, uint64_t ms) {
    uint64_t s = ms / 1000;
    unsigned days = (unsigned)(s / 86400);
    unsigned hours = (unsigned)((s % 86400) / 3600);
    unsigned mins = (unsigned)((s % 3600) / 60);
    unsigned secs = (unsigned)(s % 60);
    snprintf(b, n, "%u:%02u:%02u:%02u", days, hours, mins, secs);
}

static void toast(const char *msg) {
    snprintf(g_toast, sizeof(g_toast), "%s", msg);
    g_toast_ticks = 3;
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
        sys_munmap((unsigned int)c->shm_map, shm_total_size(c->cw, c->ch));
        c->shm_map = NULL; c->shm = NULL; c->pixels = NULL;
    }
    if (c->shm_name[0]) { sys_shm_unlink(c->shm_name); c->shm_name[0] = 0; }
    if (c->ev_name[0])  { pipe_unlink(c->ev_name);     c->ev_name[0]  = 0; }
}

static int wm_client_init(wm_client_t *c, int w, int h, int x, int y,
                          const char *title) {
    int pid = proc_getpid();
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
    req.x         = (uint32_t)x;
    req.y         = (uint32_t)y;
    req.w         = (uint32_t)w;
    req.h         = (uint32_t)h;
    req.min_w     = WIN_W_MIN;
    req.min_h     = WIN_H_MIN;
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
static void put_px(wm_client_t *c, int x, int y, unsigned int rgb) {
    if (x < 0 || y < 0 || x >= c->cw || y >= c->ch) return;
    c->pixels[y * c->cw + x] = rgb;
}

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

static void draw_round_rect(wm_client_t *c, int x, int y, int w, int h,
                            int r, unsigned int rgb) {
    if (w <= 0 || h <= 0) return;
    if (r < 1) { draw_fill_rect(c, x, y, w, h, rgb); return; }
    if (r > h / 2) r = h / 2;
    if (r > w / 2) r = w / 2;
    for (int j = 0; j < h; j++) {
        int inset = 0;
        int dy = 0;
        if (j < r) dy = r - j;
        else if (j >= h - r) dy = j - (h - r) + 1;
        if (dy) {
            while (inset < r && (r - inset) * (r - inset) + dy * dy > r * r)
                inset++;
        }
        draw_fill_rect(c, x + inset, y + j, w - 2 * inset, 1, rgb);
    }
}

static void draw_round_frame(wm_client_t *c, int x, int y, int w, int h,
                             int r, unsigned int border, unsigned int bg) {
    draw_round_rect(c, x, y, w, h, r, border);
    draw_round_rect(c, x + 1, y + 1, w - 2, h - 2, r > 1 ? r - 1 : 0, bg);
}

static void draw_ring(wm_client_t *c, int cx, int cy, int r, int th,
                      unsigned int rgb) {
    int ro = r, ri = r - th;
    if (ri < 0) ri = 0;
    for (int dy = -ro; dy <= ro; dy++) {
        for (int dx = -ro; dx <= ro; dx++) {
            int d2 = dx * dx + dy * dy;
            if (d2 > ro * ro || d2 < ri * ri) continue;
            put_px(c, cx + dx, cy + dy, rgb);
        }
    }
    mark_dirty(c, cx - ro, cy - ro, cx + ro + 1, cy + ro + 1);
}

static void draw_disc(wm_client_t *c, int cx, int cy, int r, unsigned int rgb) {
    for (int dy = -r; dy <= r; dy++) {
        for (int dx = -r; dx <= r; dx++) {
            if (dx * dx + dy * dy > r * r) continue;
            put_px(c, cx + dx, cy + dy, rgb);
        }
    }
    mark_dirty(c, cx - r, cy - r, cx + r + 1, cy + r + 1);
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
        put_px(c, x0, y0, rgb);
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

static int isqrt_i(int v) {
    int r = 0;
    if (v <= 0) return 0;
    while ((r + 1) * (r + 1) <= v) r++;
    return r;
}

static unsigned int blend(unsigned int a, unsigned int b, int ratio) {
    if (ratio < 0) ratio = 0;
    if (ratio > 100) ratio = 100;
    int ar = (a >> 16) & 0xFF, ag = (a >> 8) & 0xFF, ab = a & 0xFF;
    int br = (b >> 16) & 0xFF, bg = (b >> 8) & 0xFF, bb = b & 0xFF;
    int r = ar + (br - ar) * ratio / 100;
    int g = ag + (bg - ag) * ratio / 100;
    int bl = ab + (bb - ab) * ratio / 100;
    return ((unsigned)r << 16) | ((unsigned)g << 8) | (unsigned)bl;
}

/* ============================================================
 * 文本
 * ============================================================ */
static int text_w(const char *s) {
    if (!s) return 0;
    int w = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        uint32_t cp;
        int n = ufont_utf8_decode(p, &cp);
        int gw = wm_font_width((int)cp);
        if (!gw) gw = FONT_W;
        w += gw;
        p += n;
    }
    return w;
}

static void draw_text(wm_client_t *c, int x, int y,
                      const char *s, unsigned int rgb) {
    if (!wm_font_loaded() || !s) return;
    int start_x = x;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        uint32_t cp;
        int n = ufont_utf8_decode(p, &cp);
        const uint8_t *gl = wm_font_glyph((int)cp);
        int gw = wm_font_width((int)cp);
        if (!gw) {
            gl = wm_font_glyph('?');
            gw = wm_font_width('?');
            if (!gw) gw = FONT_W;
        }
        if (gl) {
            for (int r = 0; r < FONT_H; r++) {
                for (int j = 0; j < gw; j++) {
                    int bit = (gw == 16)
                        ? (gl[r * 2 + (j >> 3)] & (0x80 >> (j & 7)))
                        : (gl[r] & (0x80 >> j));
                    if (!bit) continue;
                    put_px(c, x + j, y + r, rgb);
                }
            }
        }
        x += gw;
        p += n;
    }
    if (x > start_x) mark_dirty(c, start_x, y, x, y + FONT_H);
}

/* 最多绘制 maxw 像素，返回实际绘制宽度 */
static int draw_text_max(wm_client_t *c, int x, int y, const char *s,
                         unsigned int rgb, int maxw) {
    if (!wm_font_loaded() || !s) return 0;
    int start_x = x;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        uint32_t cp;
        int n = ufont_utf8_decode(p, &cp);
        const uint8_t *gl = wm_font_glyph((int)cp);
        int gw = wm_font_width((int)cp);
        if (!gw) {
            gl = wm_font_glyph('?');
            gw = wm_font_width('?');
            if (!gw) gw = FONT_W;
        }
        if (x - start_x + gw > maxw) break;
        if (gl) {
            for (int r = 0; r < FONT_H; r++) {
                for (int j = 0; j < gw; j++) {
                    int bit = (gw == 16)
                        ? (gl[r * 2 + (j >> 3)] & (0x80 >> (j & 7)))
                        : (gl[r] & (0x80 >> j));
                    if (!bit) continue;
                    put_px(c, x + j, y + r, rgb);
                }
            }
        }
        x += gw;
        p += n;
    }
    if (x > start_x) mark_dirty(c, start_x, y, x, y + FONT_H);
    return x - start_x;
}

static void draw_text_right(wm_client_t *c, int right, int y,
                            const char *s, unsigned int rgb) {
    draw_text(c, right - text_w(s), y, s, rgb);
}

static void draw_text_bold(wm_client_t *c, int x, int y,
                           const char *s, unsigned int rgb) {
    draw_text(c, x, y, s, rgb);
    draw_text(c, x + 1, y, s, rgb);
}

static void draw_text_clip(wm_client_t *c, int x, int y, int maxw,
                           const char *s, unsigned int rgb) {
    if (maxw <= 0) return;
    if (text_w(s) <= maxw) {
        draw_text(c, x, y, s, rgb);
        return;
    }
    int limit = maxw - 3 * FONT_W;
    if (limit < FONT_W) return;
    int used = draw_text_max(c, x, y, s, rgb, limit);
    draw_text(c, x + used, y, "...", rgb);
}

/* 2 倍放大的标题文字（最近邻） */
static void draw_text_2x(wm_client_t *c, int x, int y,
                         const char *s, unsigned int rgb) {
    if (!wm_font_loaded() || !s) return;
    const unsigned char *p = (const unsigned char *)s;
    int cx = x;
    while (*p) {
        uint32_t cp;
        int n = ufont_utf8_decode(p, &cp);
        const uint8_t *gl = wm_font_glyph((int)cp);
        int gw = wm_font_width((int)cp);
        if (!gw) {
            gl = wm_font_glyph('?');
            gw = wm_font_width('?');
            if (!gw) gw = FONT_W;
        }
        if (gl) {
            for (int r = 0; r < FONT_H; r++) {
                for (int j = 0; j < gw; j++) {
                    int bit = (gw == 16)
                        ? (gl[r * 2 + (j >> 3)] & (0x80 >> (j & 7)))
                        : (gl[r] & (0x80 >> j));
                    if (!bit) continue;
                    put_px(c, cx + j * 2,     y + r * 2, rgb);
                    put_px(c, cx + j * 2 + 1, y + r * 2, rgb);
                    put_px(c, cx + j * 2,     y + r * 2 + 1, rgb);
                    put_px(c, cx + j * 2 + 1, y + r * 2 + 1, rgb);
                }
            }
        }
        cx += gw * 2;
        p += n;
    }
    mark_dirty(c, x, y, cx, y + FONT_H * 2);
}

/* ============================================================
 * 图标（16x16）
 * ============================================================ */
static void icon_hamburger(wm_client_t *c, int x, int y, unsigned int col) {
    for (int i = 0; i < 3; i++)
        draw_fill_rect(c, x + 1, y + 4 + i * 5, 14, 2, col);
}

static void icon_search(wm_client_t *c, int x, int y, unsigned int col) {
    draw_ring(c, x + 7, y + 6, 5, 2, col);
    draw_line(c, x + 11, y + 10, x + 15, y + 14, col);
    draw_line(c, x + 11, y + 11, x + 14, y + 14, col);
}

static void icon_chevron(wm_client_t *c, int x, int y, int dir,
                         unsigned int col) {
    /* dir 0=右 1=下 2=上 */
    if (dir == 0) {
        for (int i = 0; i < 5; i++)
            draw_fill_rect(c, x + i, y + 2 + i, 1, 9 - 2 * i, col);
    } else if (dir == 1) {
        for (int i = 0; i < 5; i++)
            draw_fill_rect(c, x + 2 + i, y + i, 9 - 2 * i, 1, col);
    } else {
        for (int i = 0; i < 5; i++)
            draw_fill_rect(c, x + 2 + i, y + 4 - i, 9 - 2 * i, 1, col);
    }
}

static void icon_process(wm_client_t *c, int x, int y, unsigned int col) {
    draw_fill_rect(c, x + 1, y + 2, 14, 1, col);
    draw_fill_rect(c, x + 1, y + 13, 14, 1, col);
    draw_fill_rect(c, x + 1, y + 2, 1, 12, col);
    draw_fill_rect(c, x + 14, y + 2, 1, 12, col);
    draw_fill_rect(c, x + 1, y + 6, 14, 1, col);
    draw_fill_rect(c, x + 4, y + 9, 3, 2, col);
    draw_fill_rect(c, x + 9, y + 9, 3, 2, col);
}

static void icon_perf(wm_client_t *c, int x, int y, unsigned int col) {
    draw_fill_rect(c, x + 1, y + 2, 14, 1, col);
    draw_fill_rect(c, x + 1, y + 11, 14, 1, col);
    draw_fill_rect(c, x + 1, y + 2, 1, 10, col);
    draw_fill_rect(c, x + 14, y + 2, 1, 10, col);
    draw_line(c, x + 3, y + 9, x + 6, y + 5, col);
    draw_line(c, x + 6, y + 5, x + 9, y + 8, col);
    draw_line(c, x + 9, y + 8, x + 12, y + 4, col);
    draw_fill_rect(c, x + 7, y + 13, 3, 1, col);
    draw_fill_rect(c, x + 5, y + 14, 7, 1, col);
}

static void icon_history(wm_client_t *c, int x, int y, unsigned int col) {
    draw_ring(c, x + 8, y + 8, 6, 2, col);
    draw_fill_rect(c, x + 7, y + 4, 2, 5, col);
    draw_fill_rect(c, x + 9, y + 7, 3, 2, col);
}

static void icon_startup(wm_client_t *c, int x, int y, unsigned int col) {
    draw_fill_rect(c, x + 7, y + 3, 2, 10, col);
    draw_line(c, x + 8, y + 3, x + 4, y + 7, col);
    draw_line(c, x + 8, y + 3, x + 12, y + 7, col);
    draw_fill_rect(c, x + 4, y + 14, 8, 1, col);
}

static void icon_users(wm_client_t *c, int x, int y, unsigned int col) {
    draw_ring(c, x + 8, y + 5, 3, 2, col);
    for (int i = 0; i < 4; i++)
        draw_fill_rect(c, x + 3 - i / 2, y + 10 + i, 10 + i, 1, col);
}

static void icon_details(wm_client_t *c, int x, int y, unsigned int col) {
    for (int i = 0; i < 3; i++) {
        draw_fill_rect(c, x + 2, y + 3 + i * 5, 2, 2, col);
        draw_fill_rect(c, x + 6, y + 3 + i * 5, 9, 2, col);
    }
}

static void icon_services(wm_client_t *c, int x, int y, unsigned int col) {
    for (int i = 0; i < 3; i++) {
        int yy = y + 3 + i * 5;
        draw_fill_rect(c, x + 1, yy, 14, 1, col);
        draw_fill_rect(c, x + 3 + i * 4, yy - 2, 3, 5, col);
    }
}

static void icon_settings(wm_client_t *c, int x, int y, unsigned int col) {
    draw_ring(c, x + 8, y + 8, 5, 2, col);
    draw_fill_rect(c, x + 7, y + 1, 2, 3, col);
    draw_fill_rect(c, x + 7, y + 12, 2, 3, col);
    draw_fill_rect(c, x + 1, y + 7, 3, 2, col);
    draw_fill_rect(c, x + 12, y + 7, 3, 2, col);
    draw_fill_rect(c, x + 7, y + 7, 2, 2, col);
}

static void icon_run(wm_client_t *c, int x, int y, unsigned int col) {
    draw_fill_rect(c, x + 1, y + 2, 14, 1, col);
    draw_fill_rect(c, x + 1, y + 13, 14, 1, col);
    draw_fill_rect(c, x + 1, y + 2, 1, 12, col);
    draw_fill_rect(c, x + 14, y + 2, 1, 12, col);
    for (int i = 0; i < 5; i++)
        draw_fill_rect(c, x + 6 + i, y + 5 + i, 1, 7 - 2 * i, col);
}

static void icon_end(wm_client_t *c, int x, int y, unsigned int col) {
    draw_ring(c, x + 8, y + 8, 6, 2, col);
    draw_line(c, x + 5, y + 5, x + 11, y + 11, col);
    draw_line(c, x + 11, y + 5, x + 5, y + 11, col);
}

static void icon_efficiency(wm_client_t *c, int x, int y, unsigned int col) {
    draw_line(c, x + 9, y + 1, x + 4, y + 8, col);
    draw_line(c, x + 4, y + 8, x + 8, y + 8, col);
    draw_line(c, x + 8, y + 8, x + 6, y + 15, col);
    draw_line(c, x + 6, y + 15, x + 12, y + 7, col);
    draw_line(c, x + 12, y + 7, x + 8, y + 7, col);
}

static void icon_more(wm_client_t *c, int x, int y, unsigned int col) {
    draw_disc(c, x + 3, y + 8, 1, col);
    draw_disc(c, x + 8, y + 8, 1, col);
    draw_disc(c, x + 13, y + 8, 1, col);
}

static void icon_disk(wm_client_t *c, int x, int y, unsigned int col) {
    draw_fill_rect(c, x + 1, y + 4, 14, 1, col);
    draw_fill_rect(c, x + 1, y + 11, 14, 1, col);
    draw_fill_rect(c, x + 1, y + 4, 1, 8, col);
    draw_fill_rect(c, x + 14, y + 4, 1, 8, col);
    draw_fill_rect(c, x + 11, y + 9, 2, 1, col);
}

static void icon_gauge(wm_client_t *c, int x, int y, unsigned int col) {
    draw_ring(c, x + 8, y + 8, 6, 2, col);
    draw_line(c, x + 8, y + 8, x + 12, y + 4, col);
    draw_fill_rect(c, x + 7, y + 7, 3, 3, col);
}

static void icon_window(wm_client_t *c, int x, int y, unsigned int col) {
    draw_fill_rect(c, x + 1, y + 2, 14, 1, col);
    draw_fill_rect(c, x + 1, y + 13, 14, 1, col);
    draw_fill_rect(c, x + 1, y + 2, 1, 12, col);
    draw_fill_rect(c, x + 14, y + 2, 1, 12, col);
    draw_fill_rect(c, x + 1, y + 5, 14, 1, col);
    draw_fill_rect(c, x + 3, y + 8, 10, 1, col);
}

/* 进程图标：彩色圆角方块 + 白色小窗 */
static unsigned int icon_color_for(const char *name) {
    static const unsigned int pal[8] = {
        0x3B82F6, 0x14B8A6, 0xA855F7, 0xF59E0B,
        0x22C55E, 0xEC4899, 0x0EA5E9, 0xEF4444,
    };
    if (strcasecmp(name, "TASKMGR") == 0) return 0x0A84FF;
    if (strcasecmp(name, "DESKTOP") == 0) return 0xE0A33E;
    unsigned int h = 2166136261u;
    for (const char *p = name; *p; p++)
        h = (h ^ (unsigned char)*p) * 16777619u;
    return pal[h & 7];
}

static void draw_app_icon(wm_client_t *c, int x, int y, const char *name) {
    unsigned int col = icon_color_for(name);
    draw_round_rect(c, x, y, 14, 14, 3, blend(col, 0x000000, 15));
    draw_fill_rect(c, x + 4, y + 4, 7, 1, 0xFFFFFF);
    draw_fill_rect(c, x + 4, y + 4, 1, 6, 0xFFFFFF);
    draw_fill_rect(c, x + 10, y + 4, 1, 6, 0xFFFFFF);
    draw_fill_rect(c, x + 4, y + 9, 7, 1, 0xFFFFFF);
}

/* ============================================================
 * 交互命中区
 * ============================================================ */
enum {
    HIT_NONE,
    HIT_HAMBURGER,
    HIT_NAV,
    HIT_BTN,
    HIT_SEARCH,
    HIT_PERF_CARD,
    HIT_SETTING,
    HIT_LINK,
};

struct hit {
    int x, y, w, h;
    int action;
    int arg;
};

static struct hit g_hits[24];
static int      g_hit_count;

static void hit_add(int x, int y, int w, int h, int action, int arg) {
    if (g_hit_count >= (int)(sizeof(g_hits) / sizeof(g_hits[0]))) return;
    struct hit *p = &g_hits[g_hit_count++];
    p->x = x; p->y = y; p->w = w; p->h = h;
    p->action = action; p->arg = arg;
}

static int hit_test(int mx, int my) {
    for (int i = g_hit_count - 1; i >= 0; i--) {
        struct hit *p = &g_hits[i];
        if (mx >= p->x && mx < p->x + p->w &&
            my >= p->y && my < p->y + p->h)
            return i;
    }
    return -1;
}

/* ============================================================
 * 数据层
 * ============================================================ */
static void cpuid_leaf(uint32_t leaf, uint32_t sub,
                       uint32_t *a, uint32_t *b, uint32_t *c_, uint32_t *d) {
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile("cpuid"
                     : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                     : "a"(leaf), "c"(sub));
    *a = eax; *b = ebx; *c_ = ecx; *d = edx;
}

static uint64_t rdtsc_now(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static void cpu_probe(void) {
    uint32_t a, b, c, d;
    uint32_t max_leaf = 0, max_ext = 0;

    cpuid_leaf(0, 0, &a, &b, &c, &d);
    max_leaf = a;

    cpuid_leaf(0x80000000u, 0, &a, &b, &c, &d);
    max_ext = a;

    if (max_ext >= 0x80000004u) {
        char *p = g_cpu_brand;
        for (uint32_t leaf = 0x80000002u; leaf <= 0x80000004u; leaf++) {
            cpuid_leaf(leaf, 0, &a, &b, &c, &d);
            memcpy(p, &a, 4);
            memcpy(p + 4, &b, 4);
            memcpy(p + 8, &c, 4);
            memcpy(p + 12, &d, 4);
            p += 16;
        }
        *p = 0;
        char *s = g_cpu_brand;
        while (*s == ' ') s++;
        if (s != g_cpu_brand) memmove(g_cpu_brand, s, strlen(s) + 1);
        size_t len = strlen(g_cpu_brand);
        while (len && g_cpu_brand[len - 1] == ' ') g_cpu_brand[--len] = 0;
    }
    if (!g_cpu_brand[0])
        snprintf(g_cpu_brand, sizeof(g_cpu_brand), "HeliumOS Virtual CPU");

    g_cpu_logical = 1;
    g_cpu_cores = 1;
    g_cpu_virt = 0;
    if (max_leaf >= 1) {
        cpuid_leaf(1, 0, &a, &b, &c, &d);
        uint32_t logical = (b >> 16) & 0xFF;
        if (logical) g_cpu_logical = logical;
        if (d & (1u << 28)) {          /* HTT */
            g_cpu_cores = g_cpu_logical > 1 ? g_cpu_logical / 2 : 1;
        } else {
            g_cpu_cores = g_cpu_logical;
        }
        if (c & (1u << 5)) g_cpu_virt = 1;     /* VMX */
        if (max_ext >= 0x80000001u) {
            cpuid_leaf(0x80000001u, 0, &a, &b, &c, &d);
            if (c & (1u << 2)) g_cpu_virt = 1; /* SVM */
        }
        /* 基础频率：leaf 0x16 优先 */
        if (max_leaf >= 0x16u) {
            cpuid_leaf(0x16u, 0, &a, &b, &c, &d);
            if (a) g_cpu_base_mhz = a;
        }
        if (!g_cpu_base_mhz && max_leaf >= 0x15u) {
            uint32_t den, num, base;
            cpuid_leaf(0x15u, 0, &a, &b, &c, &d);
            num = a; den = b; base = c;
            if (num && den && base)
                g_cpu_base_mhz = (uint32_t)((uint64_t)num * base / den / 1000000u);
        }
    }

    /* 缓存：AMD 0x80000005/6 */
    if (max_ext >= 0x80000005u) {
        cpuid_leaf(0x80000005u, 0, &a, &b, &c, &d);
        g_cpu_l1_kb = (c >> 24) & 0xFF;
    }
    if (max_ext >= 0x80000006u) {
        cpuid_leaf(0x80000006u, 0, &a, &b, &c, &d);
        g_cpu_l2_kb = (c >> 16) & 0xFFFF;
        g_cpu_l3_kb = ((d >> 18) & 0x3FFF) * 512;
    }
    /* Intel 确定性缓存参数 */
    if (!g_cpu_l2_kb && max_leaf >= 4) {
        for (uint32_t sub = 0; sub < 8; sub++) {
            cpuid_leaf(4, sub, &a, &b, &c, &d);
            uint32_t type = a & 0x1F;
            if (!type) break;
            uint32_t level = (a >> 5) & 7;
            uint32_t ways = ((b >> 22) & 0x3FF) + 1;
            uint32_t parts = ((b >> 12) & 0x3FF) + 1;
            uint32_t line = (b & 0xFFF) + 1;
            uint32_t sets = c + 1;
            uint32_t kb = (ways * parts * line * sets) / 1024;
            if (level == 1) g_cpu_l1_kb = kb;
            else if (level == 2) g_cpu_l2_kb = kb;
            else if (level == 3) g_cpu_l3_kb = kb;
        }
    }
}

static void cpu_measure_speed(void) {
    uint64_t t0 = rdtsc_now();
    sys_sleep_ms(60);
    uint64_t t1 = rdtsc_now();
    if (t1 <= t0) return;
    uint64_t hz = (t1 - t0) * 1000u / 60u;
    g_tsc_hz = hz;
    g_cpu_speed_x100 = (uint32_t)(hz / 10000000u);
    /* 拿不到 CPUID 标称频率时，用实测值兜底 */
    if (!g_cpu_base_mhz && g_cpu_speed_x100)
        g_cpu_base_mhz = g_cpu_speed_x100 * 10u;
}

static int is_expanded(uint32_t pid) {
    for (int i = 0; i < g_expanded_count; i++)
        if (g_expanded[i] == pid) return 1;
    return 0;
}

static void set_expanded(uint32_t pid, int on) {
    int found = -1;
    for (int i = 0; i < g_expanded_count; i++)
        if (g_expanded[i] == pid) { found = i; break; }
    if (on) {
        if (found < 0 && g_expanded_count < MAX_EXPANDED)
            g_expanded[g_expanded_count++] = pid;
    } else if (found >= 0) {
        g_expanded[found] = g_expanded[--g_expanded_count];
    }
}

static int cmp_proc_idx(const void *pa, const void *pb) {
    int a = *(const int16_t *)pa;
    int b = *(const int16_t *)pb;
    int r = strcasecmp(g_proc[a].info.image, g_proc[b].info.image);
    if (r) return r;
    if (g_proc[a].info.pid < g_proc[b].info.pid) return -1;
    if (g_proc[a].info.pid > g_proc[b].info.pid) return 1;
    return 0;
}

static void push_history(uint16_t cpu, uint16_t mem, uint16_t disk) {
    g_cpu_hist[g_hist_next] = cpu;
    g_mem_hist[g_hist_next] = mem;
    g_disk_hist[g_hist_next] = disk;
    g_hist_next = (g_hist_next + 1) % CPU_HISTORY;
    if (g_sample_count < CPU_HISTORY) g_sample_count++;
}

static void history_accumulate(uint32_t pid, const char *image,
                               uint64_t cpu_delta_ms, uint8_t cls) {
    if (!ui.opt_all_history && cls == CLASS_KERNEL) return;
    int idx = -1;
    for (int i = 0; i < g_hist_count; i++) {
        if (strcasecmp(g_hist[i].image, image) == 0) { idx = i; break; }
    }
    if (idx < 0) {
        if (g_hist_count >= MAX_HISTORY) return;
        idx = g_hist_count++;
        memset(&g_hist[idx], 0, sizeof(g_hist[idx]));
        strncpy(g_hist[idx].image, image, sizeof(g_hist[idx].image) - 1);
    }
    (void)pid;
    g_hist[idx].cpu_ms += cpu_delta_ms;
}

static void build_tree(void) {
    int n = g_proc_count;

    /* 分组按进程自身类型：0 应用 / 1 后台 / 2 系统。
     * 只有同一组的父子进程才建立层级，否则（例如 desktop 的父进程
     * 是内核 init）会整棵树都挂到 init 下面，应用组就空了。 */
    for (int i = 0; i < n; i++) {
        unsigned char cls = g_proc[i].info.class;
        g_proc[i].group = (cls == CLASS_SERVICE) ? 1 :
                          (cls == CLASS_KERNEL)  ? 2 : 0;
        g_proc[i].parent = -1;
        g_proc[i].first_child = -1;
        g_proc[i].next_sibling = -1;
        g_proc[i].has_children = 0;
        g_proc[i].leader = -1;
        g_proc[i].first_thread = -1;
        g_proc[i].next_thread = -1;
    }

    /* 线程不参与进程树：按 tgid 挂到组长下面。 */
    g_leader_count = 0;
    for (int i = 0; i < n; i++) {
        if (g_proc[i].is_thread) continue;
        int16_t first = -1;
        int16_t last = -1;
        int count = 1;
        for (int j = 0; j < n; j++) {
            if (!g_proc[j].is_thread) continue;
            if (g_proc[j].info.tgid != g_proc[i].info.pid) continue;
            g_proc[j].leader = (int16_t)i;
            if (first < 0) first = (int16_t)j;
            if (last >= 0) g_proc[last].next_thread = (int16_t)j;
            last = (int16_t)j;
            count++;
        }
        g_proc[i].first_thread = first;
        g_proc[i].thread_count = (int16_t)count;
        g_leader_count++;
    }

    for (int i = 0; i < n; i++) {
        if (g_proc[i].is_thread) continue;
        /* 应用组保持平铺：HeliumOS 的 desktop/term/shell 会层层派生，
         * 全部折叠会只剩一个根，和 Windows 的多应用列表差别太大。 */
        if (g_proc[i].group == 0) continue;
        uint32_t ppid = g_proc[i].info.creator_pid;
        for (int j = 0; j < n; j++) {
            if (j == i || g_proc[j].is_thread) continue;
            if (g_proc[j].info.pid != ppid) continue;
            if (g_proc[j].group != g_proc[i].group) continue;
            g_proc[i].parent = (int16_t)j;
            break;
        }
    }

    /* 断开环 */
    for (int i = 0; i < n; i++) {
        int p = g_proc[i].parent;
        int steps = 0;
        while (p >= 0 && steps < n) {
            if (p == i) { g_proc[i].parent = -1; break; }
            p = g_proc[p].parent;
            steps++;
        }
    }

    /* 根列表按名称排序 */
    memset(g_root_count, 0, sizeof(g_root_count));
    for (int i = 0; i < n; i++) {
        if (g_proc[i].parent >= 0) continue;
        if (g_proc[i].is_thread) continue;
        int g = g_proc[i].group;
        if (g_root_count[g] < MAX_PROCS)
            g_roots[g][g_root_count[g]++] = (int16_t)i;
    }
    for (int g = 0; g < 3; g++) {
        if (g_root_count[g] > 1)
            qsort(g_roots[g], (size_t)g_root_count[g],
                  sizeof(int16_t), cmp_proc_idx);
    }

    /* 子进程按名称排序并串成链表 */
    int16_t kids[MAX_PROCS];
    for (int p = 0; p < n; p++) {
        int kn = 0;
        for (int i = 0; i < n; i++) {
            if (g_proc[i].parent == p && kn < MAX_PROCS)
                kids[kn++] = (int16_t)i;
        }
        if (kn == 0) continue;
        if (kn > 1) qsort(kids, (size_t)kn, sizeof(int16_t), cmp_proc_idx);
        g_proc[p].first_child = kids[0];
        g_proc[p].has_children = 1;
        for (int k = 0; k < kn; k++)
            g_proc[kids[k]].next_sibling = (k + 1 < kn) ? kids[k + 1] : -1;
    }

    /* 全局顺序（详细信息页只列进程，线程通过展开查看） */
    int on = 0;
    for (int i = 0; i < n; i++)
        if (!g_proc[i].is_thread) g_order[on++] = (int16_t)i;
    if (on > 1) qsort(g_order, (size_t)on, sizeof(int16_t), cmp_proc_idx);
}

static void refresh_procs(void) {
    unsigned int pids[MAX_PROCS];
    int n = proc_list(pids, MAX_PROCS);
    if (n < 0) n = 0;
    if (n > MAX_PROCS) n = MAX_PROCS;

    int count = 0;
    uint64_t latest = 0;
    uint64_t used_sum = 0;
    uint32_t mem_used = 0, mem_max = 0;

    for (int i = 0; i < n && count < MAX_PROCS; i++) {
        struct proc_info info;
        struct proc_stats st;
        if (proc_query(pids[i], &info) != 0) continue;
        int sr = proc_stats_query(pids[i], &st);

        struct proc_row *r = &g_proc[count];
        memset(r, 0, sizeof(*r));
        r->info = info;
        r->parent = -1;
        r->first_child = -1;
        r->next_sibling = -1;
        r->leader = -1;
        r->first_thread = -1;
        r->next_thread = -1;
        r->thread_count = 1;
        r->is_thread = (info.tgid && info.tgid != info.pid) ? 1 : 0;
        g_new_prev[count].pid = info.pid;
        g_new_prev[count].valid = 0;
        g_new_prev[count].cpu_ticks = 0;
        g_new_prev[count].sample_ticks = 0;

        if (sr == 0) {
            r->has_stats = 1;
            /* 线程与组长共享地址空间，内存只统计在组长上，避免重复计数。 */
            r->mem_kb = r->is_thread ? 0 : st.resident_pages * 4u;
            if (st.sample_ticks > latest) latest = st.sample_ticks;
            g_new_prev[count].valid = 1;
            g_new_prev[count].cpu_ticks = st.cpu_ticks;
            g_new_prev[count].sample_ticks = st.sample_ticks;
            for (int j = 0; j < g_prev_count; j++) {
                if (g_prev[j].pid != info.pid || !g_prev[j].valid) continue;
                if (st.sample_ticks > g_prev[j].sample_ticks &&
                    st.cpu_ticks >= g_prev[j].cpu_ticks) {
                    uint64_t dt = st.sample_ticks - g_prev[j].sample_ticks;
                    uint64_t du = st.cpu_ticks - g_prev[j].cpu_ticks;
                    uint64_t pm = du * 1000u / dt;
                    if (pm > 1000) pm = 1000;
                    r->cpu_permille = (uint16_t)pm;
                    if (!is_idle_image(info.image)) used_sum += du;
                    history_accumulate(info.pid, info.image, du,
                                       info.class);
                }
                break;
            }
        }
        mem_used += r->mem_kb;
        if (r->mem_kb > mem_max) mem_max = r->mem_kb;
        count++;
    }

    g_proc_count = count;
    g_mem_max_kb = mem_max;

    /* 系统级内存使用率：直接取内核 PMM 统计，修复“无法检测”。 */
    struct mem_info mi;
    if (sys_mem_info(&mi) == 0 && mi.total_kb) {
        g_mem_total_kb = mi.total_kb;
        g_mem_used_kb = mi.used_kb;
    } else {
        g_mem_used_kb = mem_used;
    }
    if (latest) g_uptime_ms = latest;

    if (latest > g_last_sample_ticks && g_last_sample_ticks > 0) {
        uint64_t elapsed = latest - g_last_sample_ticks;
        uint64_t pm = used_sum * 1000u / elapsed;
        if (pm > 1000) pm = 1000;
        g_sys_cpu_permille = (uint16_t)pm;
        uint32_t mem_pm = g_mem_total_kb
            ? (uint32_t)((uint64_t)g_mem_used_kb * 1000u / g_mem_total_kb)
            : 0;
        if (mem_pm > 1000) mem_pm = 1000;
        push_history(g_sys_cpu_permille, (uint16_t)mem_pm, 0);
    }
    if (latest) g_last_sample_ticks = latest;

    /* 保存本次采样，供下次计算增量 */
    g_prev_count = count;
    for (int i = 0; i < count; i++) g_prev[i] = g_new_prev[i];

    build_tree();
}

/* 重新生成可见行（分组 / 展开 / 搜索过滤） */
static void view_add(int16_t proc, int16_t group, int depth, int header) {
    if (g_view_count >= (int)(sizeof(g_view) / sizeof(g_view[0]))) return;
    struct view_row *v = &g_view[g_view_count++];
    v->proc = proc;
    v->group = group;
    v->depth = (uint8_t)depth;
    v->header = (uint8_t)header;
}

static void view_add_tree(int idx, int depth) {
    if (depth > 6) return;
    view_add((int16_t)idx, (int16_t)g_proc[idx].group, depth, 0);

    /* 展开多线程进程：线程作为缩进子行显示。 */
    if (is_expanded(g_proc[idx].info.pid)) {
        for (int t = g_proc[idx].first_thread; t >= 0;
             t = g_proc[t].next_thread)
            view_add((int16_t)t, (int16_t)g_proc[idx].group, depth + 1, 0);
    }

    if (g_proc[idx].has_children && is_expanded(g_proc[idx].info.pid)) {
        for (int c = g_proc[idx].first_child; c >= 0;
             c = g_proc[c].next_sibling)
            view_add_tree(c, depth + 1);
    }
}

static void build_view(void) {
    g_view_count = 0;

    if (ui.search[0]) {
        for (int k = 0; k < g_leader_count; k++) {
            int i = g_order[k];
            if (ci_contains(g_proc[i].info.image, ui.search))
                view_add((int16_t)i, (int16_t)g_proc[i].group, 0, 0);
        }
        return;
    }

    static const char *names[3] = { "应用", "后台进程", "系统进程" };
    char label[48];
    for (int g = 0; g < 3; g++) {
        if (g_root_count[g] <= 0) continue;
        snprintf(label, sizeof(label), "%s (%d)", names[g], g_root_count[g]);
        view_add(-1, (int16_t)g, 0, 1);
        for (int k = 0; k < g_root_count[g]; k++)
            view_add_tree(g_roots[g][k], 0);
    }
}

static int selected_view_index(void) {
    if (!g_selected_pid) return -1;
    for (int i = 0; i < g_view_count; i++) {
        if (g_view[i].header) continue;
        if (g_proc[g_view[i].proc].info.pid == g_selected_pid) return i;
    }
    return -1;
}

static int list_rows(void) {
    int y0 = TOPBAR_H + HEADER_H + COLHDR_H;
    int h = g_wm.ch - y0;
    return h > 0 ? h / ROW_H : 0;
}

static void ensure_visible(void) {
    int idx = selected_view_index();
    int rows = list_rows();
    if (idx < 0 || rows <= 0) return;
    if (idx < g_scroll) g_scroll = idx;
    else if (idx >= g_scroll + rows) g_scroll = idx - rows + 1;
    if (g_scroll < 0) g_scroll = 0;
}

static void clamp_scroll(void) {
    int rows = list_rows();
    int max = g_view_count - rows;
    if (max < 0) max = 0;
    if (g_scroll > max) g_scroll = max;
    if (g_scroll < 0) g_scroll = 0;
}

/* 结束选中进程 */
static void kill_selected(void) {
    if (!g_selected_pid) return;
    uint32_t pid = g_selected_pid;
    if ((int)pid == proc_getpid()) {
        wm_client_cleanup(&g_wm);
        proc_exit(128 + SIGKILL);
    }
    int h = proc_open(pid, PROC_TERMINATE);
    if (h < 0) {
        toast("无法结束该进程");
        return;
    }
    int kill_result = proc_kill(h, SIGKILL);
    int close_result = proc_close(h);
    if (kill_result < 0) {
        char msg[64];
        snprintf(msg, sizeof(msg), "结束进程 %u 失败 (%d)", pid, kill_result);
        toast(msg);
    } else {
        char msg[64];
        snprintf(msg, sizeof(msg), "已结束进程 %u", pid);
        toast(msg);
        g_selected_pid = 0;
    }
    if (close_result < 0 && kill_result >= 0) {
        /* 句柄关闭失败不影响结果展示 */
    }
    refresh_procs();
    build_view();
    clamp_scroll();
}

/* ============================================================
 * 通用表格
 * ============================================================ */
struct tcol {
    const char *title;
    int         w;       /* 0 = 自适应剩余 */
    int         align;   /* 0 左 1 右 */
};

/* 计算第 i 列宽度：固定列直接用给定值，0 表示吃掉剩余宽度 */
static int col_width(const struct tcol *cols, int n, int i,
                     int w, int x0, int x) {
    int cw = cols[i].w;
    if (cw > 0) return cw;
    int after = 0;
    for (int k = i + 1; k < n; k++) after += cols[k].w;
    cw = w - (x - x0) - after;
    if (cw < 40) cw = 40;
    return cw;
}

static void draw_table_header(wm_client_t *c, int x0, int y, int w,
                              const struct tcol *cols, int n) {
    int x = x0;
    for (int i = 0; i < n; i++) {
        int cw = col_width(cols, n, i, w, x0, x);
        if (cols[i].align == 1)
            draw_text_right(c, x + cw - 12, y + (COLHDR_H - FONT_H) / 2,
                            cols[i].title, C_TEXT2);
        else
            draw_text(c, x + 12, y + (COLHDR_H - FONT_H) / 2,
                      cols[i].title, C_TEXT2);
        x += cw;
    }
    draw_fill_rect(c, x0, y + COLHDR_H - 1, w, 1, C_LINE);
}

static void draw_table_row(wm_client_t *c, int x0, int y, int w,
                           const struct tcol *cols, int n,
                           const char *const *cells, int selected) {
    if (selected)
        draw_fill_rect(c, x0, y, w, ROW_H, C_ROW_SEL);
    int x = x0;
    for (int i = 0; i < n; i++) {
        int cw = col_width(cols, n, i, w, x0, x);
        unsigned int col = selected ? C_TEXT : C_TEXT2;
        if (cells[i] && cells[i][0]) {
            if (cols[i].align == 1)
                draw_text_right(c, x + cw - 12, y + (ROW_H - FONT_H) / 2,
                                cells[i], col);
            else
                draw_text_clip(c, x + 12, y + (ROW_H - FONT_H) / 2,
                               cw - 20, cells[i], col);
        }
        x += cw;
    }
}

/* 带进程图标的表格行（详细信息 / 服务） */
static void draw_table_row_icon(wm_client_t *c, int x0, int y, int w,
                                const struct tcol *cols, int n,
                                const char *const *cells, const char *image,
                                int selected) {
    if (selected)
        draw_fill_rect(c, x0, y, w, ROW_H, C_ROW_SEL);
    int x = x0;
    for (int i = 0; i < n; i++) {
        int cw = col_width(cols, n, i, w, x0, x);
        unsigned int col = selected ? C_TEXT : C_TEXT2;
        if (i == 0) {
            draw_app_icon(c, x0 + 10, y + 5, image);
            if (cells[0] && cells[0][0])
                draw_text_clip(c, x0 + 30, y + (ROW_H - FONT_H) / 2,
                               cw - 38, cells[0], col);
        } else if (cells[i] && cells[i][0]) {
            if (cols[i].align == 1)
                draw_text_right(c, x + cw - 12, y + (ROW_H - FONT_H) / 2,
                                cells[i], col);
            else
                draw_text_clip(c, x + 12, y + (ROW_H - FONT_H) / 2,
                               cw - 20, cells[i], col);
        }
        x += cw;
    }
}

static void draw_scrollbar(wm_client_t *c, int x, int y, int h,
                           int total, int visible, int scroll) {
    if (total <= visible || h < 20) return;
    int track_w = 4;
    int bar_h = h * visible / total;
    if (bar_h < 20) bar_h = 20;
    int max = total - visible;
    int bar_y = y + (max > 0 ? (h - bar_h) * scroll / max : 0);
    draw_round_rect(c, x, y, track_w, h, 2, 0x2A2A2A);
    draw_round_rect(c, x, bar_y, track_w, bar_h, 2, 0x5A5A5A);
}

/* ============================================================
 * 顶部搜索条
 * ============================================================ */
static void draw_topbar(wm_client_t *c) {
    draw_fill_rect(c, 0, 0, c->cw, TOPBAR_H, C_BG);

    int bw = 420;
    if (bw > c->cw - 160) bw = c->cw - 160;
    int bx = (c->cw - bw) / 2;
    int by = 5, bh = 28;

    if (ui.search_active)
        draw_round_frame(c, bx, by, bw, bh, 6, C_ACCENT, 0x262626);
    else
        draw_round_frame(c, bx, by, bw, bh, 6, 0x3A3A3A, 0x2B2B2B);

    icon_search(c, bx + 9, by + 6,
                ui.search_active ? C_TEXT : C_TEXT3);

    int tx = bx + 30, ty = by + 6;
    if (ui.search[0]) {
        draw_text(c, tx, ty, ui.search, C_TEXT);
        if (ui.search_active)
            draw_fill_rect(c, tx + text_w(ui.search) + 1, ty + 1, 1, 14,
                           C_ACCENT);
    } else {
        draw_text(c, tx, ty, "键入要搜索的名称、发布者或 PID", C_TEXT3);
    }

    hit_add(bx, by, bw, bh, HIT_SEARCH, 0);
    draw_fill_rect(c, 0, TOPBAR_H - 1, c->cw, 1, C_LINE_SOFT);
}

/* ============================================================
 * 左侧导航
 * ============================================================ */
static void draw_nav_icon(wm_client_t *c, int idx, int x, int y,
                          unsigned int col) {
    switch (idx) {
    case 0: icon_process(c, x, y, col);  break;
    case 1: icon_perf(c, x, y, col);     break;
    case 2: icon_history(c, x, y, col);  break;
    case 3: icon_startup(c, x, y, col);  break;
    case 4: icon_users(c, x, y, col);    break;
    case 5: icon_details(c, x, y, col);  break;
    case 6: icon_services(c, x, y, col); break;
    default: break;
    }
}

static void draw_nav_item(wm_client_t *c, int idx, const char *label,
                          int y, int w, int active) {
    int item_x = 8;
    int item_w = w - 16;
    if (active) {
        draw_round_rect(c, item_x, y, item_w, NAV_ITEM_H, 4, C_NAV_SEL);
        draw_fill_rect(c, item_x, y + 9, 3, NAV_ITEM_H - 18, C_ACCENT);
    }
    int icon_x = item_x + (ui.sidebar_full ? 14 : 12);
    draw_nav_icon(c, idx, icon_x, y + 10, active ? C_TEXT : C_TEXT2);
    if (ui.sidebar_full)
        draw_text(c, item_x + 44, y + 10, label,
                  active ? C_TEXT : C_TEXT2);
    hit_add(item_x, y, item_w, NAV_ITEM_H, HIT_NAV,
            idx < PAGE_COUNT ? idx : PAGE_SETTINGS);
}

static void draw_sidebar(wm_client_t *c) {
    int w = sidebar_w();
    draw_fill_rect(c, 0, TOPBAR_H, w, c->ch - TOPBAR_H, C_SIDEBAR);
    draw_fill_rect(c, w - 1, TOPBAR_H, 1, c->ch - TOPBAR_H, C_LINE);

    int hx = ui.sidebar_full ? 16 : 12;
    int hy = TOPBAR_H + 12;
    icon_hamburger(c, hx, hy, C_TEXT2);
    hit_add(hx - 6, hy - 6, 28, 28, HIT_HAMBURGER, 0);

    static const char *labels[7] = {
        "进程", "性能", "应用历史记录", "启动应用",
        "用户", "详细信息", "服务",
    };
    int y = TOPBAR_H + 52;
    for (int i = 0; i < 7; i++) {
        draw_nav_item(c, i, labels[i], y, w, ui.page == i);
        y += NAV_ITEM_H + NAV_ITEM_GAP;
    }

    /* 底部设置 */
    int sy = c->ch - NAV_ITEM_H - 8;
    int item_x = 8;
    int item_w = w - 16;
    if (ui.page == PAGE_SETTINGS) {
        draw_round_rect(c, item_x, sy, item_w, NAV_ITEM_H, 4, C_NAV_SEL);
        draw_fill_rect(c, item_x, sy + 9, 3, NAV_ITEM_H - 18, C_ACCENT);
    }
    int icon_x = item_x + (ui.sidebar_full ? 14 : 12);
    icon_settings(c, icon_x, sy + 10,
                  ui.page == PAGE_SETTINGS ? C_TEXT : C_TEXT2);
    if (ui.sidebar_full)
        draw_text(c, item_x + 44, sy + 10, "设置",
                  ui.page == PAGE_SETTINGS ? C_TEXT : C_TEXT2);
    hit_add(item_x, sy, item_w, NAV_ITEM_H, HIT_NAV, PAGE_SETTINGS);
}

/* ============================================================
 * 页面标题栏 + 操作按钮
 * ============================================================ */
enum {
    BTN_RUN = 1, BTN_END, BTN_EFF, BTN_MORE,
    BTN_DISCONNECT, BTN_MANAGE, BTN_START, BTN_STOP, BTN_RESTART,
};

struct hbtn {
    const char  *label;
    int          action;
    int          enabled;
    int          x, w;
};

static struct hbtn g_btns[6];
static int g_btn_count;

static void btn_icon(wm_client_t *c, int action, int x, int y,
                     unsigned int col) {
    switch (action) {
    case BTN_RUN:        icon_run(c, x, y, col);        break;
    case BTN_END:        icon_end(c, x, y, col);        break;
    case BTN_EFF:        icon_efficiency(c, x, y, col); break;
    case BTN_DISCONNECT: icon_end(c, x, y, col);        break;
    case BTN_MANAGE:     icon_users(c, x, y, col);      break;
    case BTN_START:      icon_run(c, x, y, col);        break;
    case BTN_STOP:       icon_end(c, x, y, col);        break;
    case BTN_RESTART:    icon_history(c, x, y, col);    break;
    default:             icon_more(c, x, y, col);       break;
    }
}

static void layout_buttons(int page, int right, int y) {
    struct { const char *label; int action; int enabled; } defs[6];
    int n = 0;

    switch (page) {
    case PAGE_PROCESSES:
        defs[n].label = "运行新任务"; defs[n].action = BTN_RUN; defs[n].enabled = 1; n++;
        defs[n].label = "结束任务";   defs[n].action = BTN_END; defs[n].enabled = g_selected_pid != 0; n++;
        defs[n].label = "效率模式";   defs[n].action = BTN_EFF; defs[n].enabled = 0; n++;
        break;
    case PAGE_PERFORMANCE:
    case PAGE_HISTORY:
    case PAGE_STARTUP:
        defs[n].label = "运行新任务"; defs[n].action = BTN_RUN; defs[n].enabled = 1; n++;
        break;
    case PAGE_USERS:
        defs[n].label = "运行新任务";   defs[n].action = BTN_RUN; defs[n].enabled = 1; n++;
        defs[n].label = "断开连接";     defs[n].action = BTN_DISCONNECT; defs[n].enabled = 0; n++;
        defs[n].label = "管理用户账户"; defs[n].action = BTN_MANAGE; defs[n].enabled = 0; n++;
        break;
    case PAGE_DETAILS:
        defs[n].label = "运行新任务"; defs[n].action = BTN_RUN; defs[n].enabled = 1; n++;
        defs[n].label = "结束任务";   defs[n].action = BTN_END; defs[n].enabled = g_selected_pid != 0; n++;
        break;
    case PAGE_SERVICES:
        defs[n].label = "运行新任务"; defs[n].action = BTN_RUN; defs[n].enabled = 1; n++;
        defs[n].label = "启动";       defs[n].action = BTN_START; defs[n].enabled = 0; n++;
        defs[n].label = "停止";       defs[n].action = BTN_STOP; defs[n].enabled = 0; n++;
        defs[n].label = "重启";       defs[n].action = BTN_RESTART; defs[n].enabled = 0; n++;
        break;
    default:
        break;
    }
    defs[n].label = ""; defs[n].action = BTN_MORE; defs[n].enabled = 1; n++;

    int widths[6];
    int total = 0;
    for (int i = 0; i < n; i++) {
        if (defs[i].action == BTN_MORE) widths[i] = 34;
        else widths[i] = 12 + 16 + 6 + text_w(defs[i].label) + 12;
        total += widths[i] + 4;
    }
    if (total > 0) total -= 4;

    int x = right - total;
    g_btn_count = n;
    for (int i = 0; i < n; i++) {
        g_btns[i].label = defs[i].label;
        g_btns[i].action = defs[i].action;
        g_btns[i].enabled = defs[i].enabled;
        g_btns[i].x = x;
        g_btns[i].w = widths[i];
        x += widths[i] + 4;
    }
    (void)y;
}

static void draw_page_header(wm_client_t *c) {
    int x0 = sidebar_w();
    draw_fill_rect(c, x0, TOPBAR_H, c->cw - x0, HEADER_H, C_BG);
    draw_text_bold(c, x0 + 16, TOPBAR_H + 13, page_title(ui.page), C_TEXT);

    if (ui.page != PAGE_SETTINGS) {
        layout_buttons(ui.page, c->cw - 16, TOPBAR_H + 8);
        for (int i = 0; i < g_btn_count; i++) {
            struct hbtn *b = &g_btns[i];
            unsigned int col = b->enabled ? C_TEXT2 : C_DISABLED;
            if (b->action == BTN_MORE) {
                icon_more(c, b->x + 9, TOPBAR_H + 13, col);
            } else {
                btn_icon(c, b->action, b->x + 10, TOPBAR_H + 13, col);
                draw_text(c, b->x + 32, TOPBAR_H + 13, b->label, col);
            }
            hit_add(b->x, TOPBAR_H + 8, b->w, 26, HIT_BTN, i);
        }
    }
    draw_fill_rect(c, x0, TOPBAR_H + HEADER_H - 1, c->cw - x0, 1, C_LINE);
}

/* ============================================================
 * 图表
 * ============================================================ */
static void draw_graph(wm_client_t *c, int x, int y, int w, int h,
                       const uint16_t *vals, int count, int next,
                       unsigned int line_rgb, unsigned int fill_rgb,
                       int show_grid) {
    if (w < 20 || h < 20) return;
    draw_fill_rect(c, x, y, w, h, C_GRAPH_BG);

    if (show_grid) {
        for (int i = 1; i < 10; i++)
            draw_fill_rect(c, x + w * i / 10, y, 1, h, C_GRAPH_GRID);
        for (int j = 1; j < 8; j++)
            draw_fill_rect(c, x, y + h * j / 8, w, 1, C_GRAPH_GRID);
    }
    draw_fill_rect(c, x, y, w, 1, 0x3A3A3A);
    draw_fill_rect(c, x, y + h - 1, w, 1, 0x3A3A3A);
    draw_fill_rect(c, x, y, 1, h, 0x3A3A3A);
    draw_fill_rect(c, x + w - 1, y, 1, h, 0x3A3A3A);

    if (count <= 0) return;
    int first = next - count;
    while (first < 0) first += CPU_HISTORY;

    int prev_y = -1;
    for (int px = 0; px < w; px++) {
        int idx = (count > 1) ? px * (count - 1) / (w - 1) : 0;
        int v = vals[(first + idx) % CPU_HISTORY];
        if (v > 1000) v = 1000;
        int gy = y + h - 2 - (h - 4) * v / 1000;
        draw_fill_rect(c, x + px, gy, 1, y + h - 1 - gy, fill_rgb);
        if (prev_y >= 0) draw_line(c, x + px - 1, prev_y, x + px, gy, line_rgb);
        prev_y = gy;
    }
}

static void draw_spark(wm_client_t *c, int x, int y, int w, int h,
                       const uint16_t *vals, int count, int next,
                       unsigned int line_rgb, unsigned int fill_rgb) {
    draw_graph(c, x, y, w, h, vals, count, next, line_rgb, fill_rgb, 0);
}

/* ============================================================
 * 进程页
 * ============================================================ */
struct pcol {
    int name_x, name_w;
    int state_x, state_w;
    int cpu_x, cpu_w;
    int mem_x, mem_w;
    int disk_x, disk_w;
};

static void proc_cols(int x0, int w, struct pcol *o) {
    int state_w = g_col_state_w;
    int cpu_w   = g_col_cpu_w;
    int mem_w   = g_col_mem_w;
    int disk_w  = 100;
    int name_w  = g_col_name_w > 0 ? g_col_name_w
                                   : w - (state_w + cpu_w + mem_w + disk_w);

    if (name_w < 160) name_w = 160;
    if (state_w < 60) state_w = 60;
    if (cpu_w < 60) cpu_w = 60;
    if (mem_w < 60) mem_w = 60;

    /* 窗口变窄时先压缩磁盘列，再压缩名称列。 */
    int fixed = state_w + cpu_w + mem_w + disk_w;
    if (name_w + fixed > w) {
        disk_w = w - name_w - state_w - cpu_w - mem_w;
        if (disk_w < 60) {
            disk_w = 60;
            name_w = w - (state_w + cpu_w + mem_w + disk_w);
        }
    }
    if (name_w < 120) name_w = 120;

    o->name_x = x0;   o->name_w = name_w;
    o->state_x = o->name_x + name_w;   o->state_w = state_w;
    o->cpu_x = o->state_x + state_w;   o->cpu_w = cpu_w;
    o->mem_x = o->cpu_x + cpu_w;       o->mem_w = mem_w;
    o->disk_x = o->mem_x + mem_w;      o->disk_w = disk_w;
}

static void draw_heat_cell(wm_client_t *c, int x, int y, int w, int h,
                           int ratio, int intensity_max) {
    if (ratio <= 0) return;
    if (ratio > 100) ratio = 100;
    int sq = isqrt_i(ratio * 100);
    int amt = 8 + intensity_max * sq / 100;
    draw_fill_rect(c, x, y, w, h, blend(C_BG, C_HEAT_BLUE, amt));
}

static void draw_group_header(wm_client_t *c, int x0, int w, int y,
                              int group, int first) {
    static const char *names[3] = { "应用", "后台进程", "系统进程" };
    char label[48];
    snprintf(label, sizeof(label), "%s (%d)", names[group], g_root_count[group]);
    if (!first)
        draw_fill_rect(c, x0, y, w, 1, C_LINE_SOFT);
    draw_text_bold(c, x0 + 12, y + 5, label, C_TEXT);
}

static void draw_proc_row(wm_client_t *c, int x0, int y, struct view_row *v,
                          struct pcol *pc) {
    struct proc_row *p = &g_proc[v->proc];
    int selected = (p->info.pid == g_selected_pid);
    int ind = v->depth * 18;

    if (selected)
        draw_fill_rect(c, x0, y, pc->disk_x + pc->disk_w - x0, ROW_H,
                       C_ROW_SEL);

    /* 热力底色 */
    draw_heat_cell(c, pc->cpu_x, y, pc->cpu_w, ROW_H,
                   p->cpu_permille / 10, 45);
    if (g_mem_max_kb && p->mem_kb) {
        int ratio = (int)((uint64_t)p->mem_kb * 100u / g_mem_max_kb);
        if (ratio < 1) ratio = 1;      /* 与 Windows 一样保留最低一档底色 */
        draw_heat_cell(c, pc->mem_x, y, pc->mem_w, ROW_H, ratio, 78);
    }

    int cy = y + (ROW_H - 16) / 2;
    int expandable = p->has_children || p->thread_count > 1;
    if (!p->is_thread && expandable)
        icon_chevron(c, x0 + 10 + ind, y + 7,
                     is_expanded(p->info.pid) ? 1 : 0, C_TEXT3);

    draw_app_icon(c, x0 + 26 + ind, y + 5, p->info.image);

    char namebuf[64];
    const char *shown = p->info.image;
    if (p->is_thread) {
        snprintf(namebuf, sizeof(namebuf), "线程 %u", p->info.tid);
        shown = namebuf;
    } else if (p->thread_count > 1) {
        snprintf(namebuf, sizeof(namebuf), "%s (%d)", p->info.image,
                 p->thread_count);
        shown = namebuf;
    }
    draw_text_clip(c, x0 + 46 + ind, cy,
                   pc->name_w - 52 - ind, shown,
                   selected ? C_TEXT : 0xE6E6E6);

    if (p->info.state == 4)
        draw_text(c, pc->state_x + 12, cy, "已挂起", C_TEXT3);

    char b[40];
    if (p->has_stats) fmt_pct(b, sizeof(b), p->cpu_permille);
    else snprintf(b, sizeof(b), "--");
    draw_text_right(c, pc->cpu_x + pc->cpu_w - 12, cy, b, C_TEXT2);

    if (p->has_stats && !p->is_thread) fmt_mb(b, sizeof(b), p->mem_kb);
    else snprintf(b, sizeof(b), "--");
    draw_text_right(c, pc->mem_x + pc->mem_w - 12, cy, b, C_TEXT2);

    if (p->is_thread) snprintf(b, sizeof(b), "--");
    else snprintf(b, sizeof(b), "0 MB/秒");
    draw_text_right(c, pc->disk_x + pc->disk_w - 12, cy, b, C_TEXT2);
}

static void draw_processes(wm_client_t *c) {
    int x0 = sidebar_w();
    int w = c->cw - x0;
    int y = TOPBAR_H + HEADER_H;
    struct pcol pc;
    proc_cols(x0, w, &pc);

    /* 列标题 */
    draw_fill_rect(c, x0, y, w, COLHDR_H, C_BG);

    char buf[40];
    fmt_pct(buf, sizeof(buf), g_sys_cpu_permille);
    draw_text_bold(c, pc.cpu_x + pc.cpu_w - 12 - text_w(buf), y + 4, buf, C_TEXT);

    uint32_t mem_pm = g_mem_total_kb
        ? (uint32_t)((uint64_t)g_mem_used_kb * 100u / g_mem_total_kb) : 0;
    fmt_pct(buf, sizeof(buf), mem_pm * 10);
    draw_text_bold(c, pc.mem_x + pc.mem_w - 12 - text_w(buf), y + 4, buf, C_TEXT);

    draw_text_bold(c, pc.disk_x + pc.disk_w - 12 - text_w("0%"), y + 4,
                   "0%", C_TEXT);

    draw_text(c, x0 + 12, y + 26, "名称", C_TEXT2);
    icon_chevron(c, x0 + 12 + text_w("名称") + 8, y + 8, 2, C_TEXT3);
    draw_text(c, pc.state_x + 12, y + 26, "状态", C_TEXT2);
    draw_text(c, pc.cpu_x + 12, y + 26, "CPU", C_TEXT2);
    draw_text(c, pc.mem_x + 12, y + 26, "内存", C_TEXT2);
    draw_text(c, pc.disk_x + 12, y + 26, "磁盘", C_TEXT2);

    /* 可拖动的列分隔线 */
    draw_fill_rect(c, pc.state_x, y + 8, 1, COLHDR_H - 16, C_LINE_SOFT);
    draw_fill_rect(c, pc.cpu_x, y + 8, 1, COLHDR_H - 16, C_LINE_SOFT);
    draw_fill_rect(c, pc.mem_x, y + 8, 1, COLHDR_H - 16, C_LINE_SOFT);
    draw_fill_rect(c, pc.disk_x, y + 8, 1, COLHDR_H - 16, C_LINE_SOFT);

    draw_fill_rect(c, x0, y + COLHDR_H - 1, w, 1, C_LINE);

    /* 行 */
    int rows_y = y + COLHDR_H;
    int rows = list_rows();
    build_view();
    clamp_scroll();
    int end = g_scroll + rows;
    if (end > g_view_count) end = g_view_count;
    for (int i = g_scroll; i < end; i++) {
        int ry = rows_y + (i - g_scroll) * ROW_H;
        struct view_row *v = &g_view[i];
        if (v->header)
            draw_group_header(c, x0, w, ry, v->group, i == g_scroll);
        else
            draw_proc_row(c, x0, ry, v, &pc);
    }

    if (g_view_count == 0) {
        draw_text(c, x0 + 16, rows_y + 8,
                  ui.search[0] ? "没有匹配的进程" : "正在读取进程列表...",
                  C_TEXT3);
    }

    draw_scrollbar(c, c->cw - 6, rows_y, rows * ROW_H,
                   g_view_count, rows, g_scroll);
}

/* ============================================================
 * 性能页
 * ============================================================ */
static void draw_perf_stat_line(wm_client_t *c, int x, int y, int w,
                                const char *label, const char *value) {
    draw_text(c, x, y, label, C_TEXT3);
    draw_text_right(c, x + w, y, value, C_TEXT2);
}

static void draw_perf_page(wm_client_t *c) {
    int x0 = sidebar_w();
    int y = TOPBAR_H + HEADER_H;
    int card_w = 200, card_h = 84;

    if (ui.perf_kind > 1) ui.perf_kind = 0;

    for (int i = 0; i < 2; i++) {
        int cy = y + 12 + i * (card_h + 6);
        int sel = (ui.perf_kind == i);
        if (sel)
            draw_round_rect(c, x0 + 12, cy, card_w, card_h, 4, C_CARD);

        int gx = x0 + 20, gy = cy + 14;
        if (i == 0)
            draw_spark(c, gx, gy, 44, 44, g_cpu_hist, g_sample_count,
                       g_hist_next, C_GRAPH_LINE, C_GRAPH_FILL);
        else
            draw_spark(c, gx, gy, 44, 44, g_mem_hist, g_sample_count,
                       g_hist_next, C_GRAPH_LINE, C_GRAPH_FILL);

        int tx = x0 + 76;
        char b[40];
        if (i == 0) {
            draw_text(c, tx, cy + 12, "CPU", C_TEXT);
            snprintf(b, sizeof(b), "%u%% %u.%02u GHz",
                     g_sys_cpu_permille / 10,
                     g_cpu_speed_x100 / 100, g_cpu_speed_x100 % 100);
            draw_text(c, tx, cy + 32, b, C_TEXT2);
        } else {
            draw_text(c, tx, cy + 12, "内存", C_TEXT);
            uint32_t pm = g_mem_total_kb
                ? (uint32_t)((uint64_t)g_mem_used_kb * 100u / g_mem_total_kb) : 0;
            char used[32], tot[32];
            fmt_mb(used, sizeof(used), g_mem_used_kb);
            fmt_gb_or_mb(tot, sizeof(tot), g_mem_total_kb);
            snprintf(b, sizeof(b), "%u%% %s", pm, used);
            draw_text(c, tx, cy + 32, b, C_TEXT2);
            draw_text(c, tx, cy + 52, "共 ", C_TEXT3);
            draw_text(c, tx + text_w("共 "), cy + 52, tot, C_TEXT3);
        }
        hit_add(x0 + 12, cy, card_w, card_h, HIT_PERF_CARD, i);
    }

    /* 右侧详情 */
    int rx = x0 + 236;
    int rw = c->cw - rx - 20;
    if (rw < 120) return;

    int ty = y + 8;
    const char *title = ui.perf_kind == 0 ? "CPU" : "内存";
    draw_text_2x(c, rx, ty, title, C_TEXT);
    int tw = text_w(title) * 2;

    const char *sub = "";
    char subbuf[64];
    if (ui.perf_kind == 0) {
        sub = g_cpu_brand;
    } else {
        char used[32], total[32];
        fmt_mb(used, sizeof(used), g_mem_used_kb);
        fmt_gb_or_mb(total, sizeof(total), g_mem_total_kb);
        snprintf(subbuf, sizeof(subbuf), "%s / %s", used, total);
        sub = subbuf;
    }
    draw_text(c, rx + tw + 18, ty + 14, sub, C_TEXT2);

    int gy = ty + 60;
    int gh = 300;
    if (gy + gh + 150 > c->ch) gh = c->ch - gy - 150;
    if (gh < 80) gh = 80;

    draw_text(c, rx, gy - 22, ui.perf_kind == 1 ? "内存使用率" : "% 利用率",
              C_TEXT3);
    draw_text_right(c, rx + rw, gy - 22, "100%", C_TEXT3);

    if (ui.perf_kind == 0)
        draw_graph(c, rx, gy, rw, gh, g_cpu_hist, g_sample_count, g_hist_next,
                   C_GRAPH_LINE, C_GRAPH_FILL, 1);
    else
        draw_graph(c, rx, gy, rw, gh, g_mem_hist, g_sample_count, g_hist_next,
                   C_GRAPH_LINE, C_GRAPH_FILL, 1);

    /* 图表中的活动标签 */
    {
        const char *act = ui.perf_kind == 0 ? "CPU 活动" : "内存使用率";
        int lw = text_w(act) + 16;
        int lx = rx + rw / 3, ly = gy + gh / 3;
        draw_round_frame(c, lx, ly, lw, 20, 3, 0x4A4A4A, 0x2A2A2A);
        draw_text(c, lx + 8, ly + 2, act, C_TEXT2);
    }

    char b[64];
    int span_s = CPU_HISTORY * ui.refresh_ms / 1000;
    snprintf(b, sizeof(b), "%d 秒", span_s);
    draw_text(c, rx, gy + gh + 6, b, C_TEXT3);
    draw_text_right(c, rx + rw, gy + gh + 6, "0", C_TEXT3);

    /* 统计信息 */
    int sy = gy + gh + 28;
    int col2 = rx + rw / 2 + 10;
    int cw2 = rw / 2 - 20;

    if (ui.perf_kind == 0) {
        draw_text(c, rx, sy, "利用率", C_TEXT3);
        draw_text(c, rx + 130, sy, "速度", C_TEXT3);
        fmt_pct(b, sizeof(b), g_sys_cpu_permille);
        draw_text_2x(c, rx, sy + 18, b, C_TEXT);
        snprintf(b, sizeof(b), "%u.%02u GHz",
                 g_cpu_speed_x100 / 100, g_cpu_speed_x100 % 100);
        draw_text_2x(c, rx + 130, sy + 18, b, C_TEXT);

        int sy2 = sy + 58;
        draw_text(c, rx, sy2, "进程", C_TEXT3);
        draw_text(c, rx + 90, sy2, "内存", C_TEXT3);
        snprintf(b, sizeof(b), "%d", g_leader_count);
        draw_text_bold(c, rx, sy2 + 16, b, C_TEXT);
        fmt_mb(b, sizeof(b), g_mem_used_kb);
        draw_text_bold(c, rx + 90, sy2 + 16, b, C_TEXT);

        int sy3 = sy2 + 42;
        draw_text(c, rx, sy3, "正常运行时间", C_TEXT3);
        fmt_uptime(b, sizeof(b), g_uptime_ms);
        draw_text_2x(c, rx, sy3 + 16, b, C_TEXT);

        char base[32];
        if (g_cpu_base_mhz)
            snprintf(base, sizeof(base), "%u.%02u GHz",
                     g_cpu_base_mhz / 1000, (g_cpu_base_mhz % 1000) / 10);
        else
            snprintf(base, sizeof(base), "--");
        draw_perf_stat_line(c, col2, sy, cw2, "基准速度", base);
        draw_perf_stat_line(c, col2, sy + 20, cw2, "插槽", "1");
        snprintf(b, sizeof(b), "%u", g_cpu_cores);
        draw_perf_stat_line(c, col2, sy + 40, cw2, "内核", b);
        snprintf(b, sizeof(b), "%u", g_cpu_logical);
        draw_perf_stat_line(c, col2, sy + 60, cw2, "逻辑处理器", b);
        draw_perf_stat_line(c, col2, sy + 80, cw2, "虚拟化",
                            g_cpu_virt ? "已启用" : "已禁用");
        if (g_cpu_l1_kb) snprintf(b, sizeof(b), "%u KB", g_cpu_l1_kb);
        else snprintf(b, sizeof(b), "--");
        draw_perf_stat_line(c, col2, sy + 100, cw2, "L1 缓存", b);
        if (g_cpu_l2_kb >= 1024)
            snprintf(b, sizeof(b), "%u.%u MB", g_cpu_l2_kb / 1024,
                     (g_cpu_l2_kb % 1024) * 10 / 1024);
        else if (g_cpu_l2_kb) snprintf(b, sizeof(b), "%u KB", g_cpu_l2_kb);
        else snprintf(b, sizeof(b), "--");
        draw_perf_stat_line(c, col2, sy + 120, cw2, "L2 缓存", b);
        if (g_cpu_l3_kb >= 1024)
            snprintf(b, sizeof(b), "%u.%u MB", g_cpu_l3_kb / 1024,
                     (g_cpu_l3_kb % 1024) * 10 / 1024);
        else if (g_cpu_l3_kb) snprintf(b, sizeof(b), "%u KB", g_cpu_l3_kb);
        else snprintf(b, sizeof(b), "--");
        draw_perf_stat_line(c, col2, sy + 140, cw2, "L3 缓存", b);
    } else if (ui.perf_kind == 1) {
        draw_text(c, rx, sy, "使用中", C_TEXT3);
        fmt_mb(b, sizeof(b), g_mem_used_kb);
        draw_text_2x(c, rx, sy + 18, b, C_TEXT);

        int sy2 = sy + 58;
        draw_text(c, rx, sy2, "可用", C_TEXT3);
        draw_text(c, rx + 150, sy2, "总计", C_TEXT3);
        uint32_t avail = g_mem_total_kb > g_mem_used_kb
            ? g_mem_total_kb - g_mem_used_kb : 0;
        fmt_mb(b, sizeof(b), avail);
        draw_text_bold(c, rx, sy2 + 16, b, C_TEXT);
        fmt_gb_or_mb(b, sizeof(b), g_mem_total_kb);
        draw_text_bold(c, rx + 150, sy2 + 16, b, C_TEXT);

        int sy3 = sy2 + 42;
        draw_text(c, rx, sy3, "已提交", C_TEXT3);
        fmt_mb(b, sizeof(b), g_mem_used_kb);
        draw_text_2x(c, rx, sy3 + 16, b, C_TEXT);

        char v[32];
        unsigned used_pm = g_mem_total_kb
            ? (unsigned)((uint64_t)g_mem_used_kb * 1000u / g_mem_total_kb) : 0;
        fmt_pct(v, sizeof(v), used_pm);
        draw_perf_stat_line(c, col2, sy, cw2, "使用中", v);
        fmt_mb(v, sizeof(v), avail);
        draw_perf_stat_line(c, col2, sy + 20, cw2, "可用", v);
        fmt_gb_or_mb(v, sizeof(v), g_mem_total_kb);
        draw_perf_stat_line(c, col2, sy + 40, cw2, "总计", v);
    }
}

/* ============================================================
 * 应用历史记录
 * ============================================================ */
static char g_since_text[64];

static int cmp_hist(const void *pa, const void *pb) {
    const struct hist_entry *a = (const struct hist_entry *)pa;
    const struct hist_entry *b = (const struct hist_entry *)pb;
    return strcasecmp(a->image, b->image);
}

static void fmt_cpu_time(char *b, size_t n, uint64_t ms) {
    uint64_t s = ms / 1000;
    unsigned h = (unsigned)(s / 3600);
    unsigned m = (unsigned)((s % 3600) / 60);
    unsigned sec = (unsigned)(s % 60);
    snprintf(b, n, "%u:%02u:%02u", h, m, sec);
}

static void draw_history(wm_client_t *c) {
    int x0 = sidebar_w();
    int w = c->cw - x0;
    int y = TOPBAR_H + HEADER_H;

    const char *desc = "当前用户和系统账户的资源使用情况。";
    draw_text(c, x0 + 16, y + 8, g_since_text, C_TEXT2);
    draw_text(c, x0 + 16 + text_w(g_since_text), y + 8, desc, C_TEXT2);

    const char *link = "删除使用情况历史记录";
    int lx = x0 + 16, ly = y + 32;
    draw_text(c, lx, ly, link, C_ACCENT);
    hit_add(lx, ly - 2, text_w(link), 20, HIT_LINK, 1);

    int ty = y + 64;
    struct tcol cols[4] = {
        { "名称", 0, 0 },
        { "CPU 时间", 100, 1 },
        { "网络", 90, 1 },
        { "通知", 80, 1 },
    };
    draw_table_header(c, x0, ty, w, cols, 4);

    if (g_hist_count > 1) qsort(g_hist, (size_t)g_hist_count,
                                sizeof(g_hist[0]), cmp_hist);

    int rows = (c->ch - (ty + COLHDR_H)) / ROW_H;
    if (rows < 1) rows = 1;
    int end = g_scroll + rows;
    if (end > g_hist_count) end = g_hist_count;

    for (int i = g_scroll; i < end; i++) {
        int ry = ty + COLHDR_H + (i - g_scroll) * ROW_H;
        char cells[4][40];
        char *cp[4] = { cells[0], cells[1], cells[2], cells[3] };
        snprintf(cells[0], sizeof(cells[0]), "%s", g_hist[i].image);
        fmt_cpu_time(cells[1], sizeof(cells[1]), g_hist[i].cpu_ms);
        snprintf(cells[2], sizeof(cells[2]), "0 MB");
        snprintf(cells[3], sizeof(cells[3]), "0 MB");
        draw_table_row(c, x0, ry, w, cols, 4,
                       (const char *const *)cp, 0);
    }
    draw_scrollbar(c, c->cw - 6, ty + COLHDR_H, rows * ROW_H,
                   g_hist_count, rows, g_scroll);
}

/* ============================================================
 * 启动应用
 * ============================================================ */
static void draw_startup(wm_client_t *c) {
    int x0 = sidebar_w();
    int w = c->cw - x0;
    int ty = TOPBAR_H + HEADER_H;
    struct tcol cols[3] = {
        { "名称", 0, 0 },
        { "状态", 140, 0 },
        { "启动影响", 120, 0 },
    };
    draw_table_header(c, x0, ty, w, cols, 3);
    draw_text(c, x0 + 16, ty + COLHDR_H + 10, "此列表中无启动应用。", C_TEXT3);
}

/* ============================================================
 * 用户
 * ============================================================ */
struct user_row {
    uint16_t uid;
    int      count;
    uint32_t mem_kb;
    uint32_t cpu_permille;
};

static const char *user_name(uint16_t uid, char *buf, size_t cap) {
    if (uid == 0) return "SYSTEM";
    if (uid == g_uid) return g_user;
    snprintf(buf, cap, "UID %u", uid);
    return buf;
}

static int user_is_expanded(uint16_t uid) {
    for (int i = 0; i < g_user_expanded_count; i++)
        if (g_user_expanded[i] == uid) return 1;
    return 0;
}

static void user_set_expanded(uint16_t uid, int on) {
    int found = -1;
    for (int i = 0; i < g_user_expanded_count; i++)
        if (g_user_expanded[i] == uid) { found = i; break; }
    if (on) {
        if (found < 0 && g_user_expanded_count < 16)
            g_user_expanded[g_user_expanded_count++] = uid;
    } else if (found >= 0) {
        g_user_expanded[found] = g_user_expanded[--g_user_expanded_count];
    }
}

/* 聚合用户列表：每个用户视为一个进程，统计其进程数与资源。 */
static int users_collect(struct user_row *rows, int cap) {
    int n = 0;
    for (int i = 0; i < g_proc_count; i++) {
        if (g_proc[i].is_thread) continue;
        uint16_t uid = g_proc[i].info.uid;
        int j = 0;
        for (; j < n; j++) if (rows[j].uid == uid) break;
        if (j == n) {
            if (n >= cap) continue;
            rows[n].uid = uid;
            rows[n].count = 0;
            rows[n].mem_kb = 0;
            rows[n].cpu_permille = 0;
            n++;
        }
        rows[j].count++;
        rows[j].mem_kb += g_proc[i].mem_kb;
        rows[j].cpu_permille += g_proc[i].cpu_permille;
    }
    return n;
}

/* 用户页：每个用户视为一个“多线程进程”，展开后列出其进程。 */
static void draw_users(wm_client_t *c) {
    int x0 = sidebar_w();
    int w = c->cw - x0;
    int ty = TOPBAR_H + HEADER_H;
    struct tcol cols[6] = {
        { "用户", 0, 0 },
        { "状态", 90, 0 },
        { "CPU", 80, 1 },
        { "内存", 110, 1 },
        { "磁盘", 100, 1 },
        { "网络", 90, 1 },
    };
    draw_table_header(c, x0, ty, w, cols, 6);

    struct user_row rows[16];
    int n = users_collect(rows, 16);

    /* 预计算各列起点，展开的进程行复用同一套列位置。 */
    int cx_state = x0, cx_cpu = x0, cx_mem = x0;
    {
        int cx = x0, cw;
        cw = col_width(cols, 6, 0, w, x0, cx); cx_state = cx + cw; cx += cw;
        cw = col_width(cols, 6, 1, w, x0, cx); cx_cpu   = cx + cw; cx += cw;
        cw = col_width(cols, 6, 2, w, x0, cx); cx_mem   = cx + cw;
    }

    int ry = ty + COLHDR_H;
    for (int i = 0; i < n && ry + ROW_H <= c->ch; i++) {
        uint16_t uid = rows[i].uid;
        int sel = (g_selected_uid == uid);
        int exp = user_is_expanded(uid);
        int cx = x0;
        int cw;

        if (sel) draw_fill_rect(c, x0, ry, w, ROW_H, C_ROW_SEL);
        icon_chevron(c, x0 + 8, ry + 7, exp ? 1 : 0, C_TEXT3);
        draw_disc(c, x0 + 32, ry + 8, 6, C_TEXT3);

        cw = col_width(cols, 6, 0, w, x0, cx);
        char name[32];
        const char *un = user_name(uid, name, sizeof(name));
        char label[64];
        snprintf(label, sizeof(label), "%s (%d)", un, rows[i].count);
        draw_text_clip(c, x0 + 46, ry + (ROW_H - FONT_H) / 2, cw - 52,
                       label, sel ? C_TEXT : 0xE6E6E6);
        cx += cw;

        cw = col_width(cols, 6, 1, w, x0, cx);
        draw_text(c, cx + 12, ry + (ROW_H - FONT_H) / 2, "正在运行", C_TEXT3);
        cx += cw;

        char b[40];
        cw = col_width(cols, 6, 2, w, x0, cx);
        unsigned pm = rows[i].cpu_permille;
        if (pm > 1000) pm = 1000;
        fmt_pct(b, sizeof(b), pm);
        draw_text_right(c, cx + cw - 12, ry + (ROW_H - FONT_H) / 2, b, C_TEXT2);
        cx += cw;

        cw = col_width(cols, 6, 3, w, x0, cx);
        fmt_mb(b, sizeof(b), rows[i].mem_kb);
        draw_text_right(c, cx + cw - 12, ry + (ROW_H - FONT_H) / 2, b, C_TEXT2);
        cx += cw;

        cw = col_width(cols, 6, 4, w, x0, cx);
        draw_text_right(c, cx + cw - 12, ry + (ROW_H - FONT_H) / 2,
                        "0 MB/秒", C_TEXT2);
        cx += cw;

        cw = col_width(cols, 6, 5, w, x0, cx);
        draw_text_right(c, cx + cw - 12, ry + (ROW_H - FONT_H) / 2,
                        "0 Mbps", C_TEXT2);
        ry += ROW_H;

        /* 展开：该用户的进程作为“线程”缩进显示。 */
        if (exp) {
            for (int k = 0; k < g_leader_count && ry + ROW_H <= c->ch; k++) {
                int pi = g_order[k];
                if (g_proc[pi].info.uid != uid) continue;
                int psel = (g_proc[pi].info.pid == g_selected_pid);
                if (psel) draw_fill_rect(c, x0, ry, w, ROW_H, C_ROW_SEL);
                draw_app_icon(c, x0 + 28, ry + 4, g_proc[pi].info.image);
                draw_text_clip(c, x0 + 50, ry + (ROW_H - FONT_H) / 2,
                               cx_state - x0 - 60, g_proc[pi].info.image,
                               psel ? C_TEXT : 0xE6E6E6);
                char pidbuf[24];
                snprintf(pidbuf, sizeof(pidbuf), "PID %u",
                         g_proc[pi].info.pid);
                draw_text(c, cx_state + 12, ry + (ROW_H - FONT_H) / 2,
                          pidbuf, C_TEXT3);
                fmt_pct(b, sizeof(b), g_proc[pi].cpu_permille);
                draw_text_right(c, cx_cpu + 60, ry + (ROW_H - FONT_H) / 2,
                                b, C_TEXT2);
                fmt_mb(b, sizeof(b), g_proc[pi].mem_kb);
                draw_text_right(c, cx_mem + 80, ry + (ROW_H - FONT_H) / 2,
                                b, C_TEXT2);
                ry += ROW_H;
            }
        }
    }
}

/* ============================================================
 * 详细信息
 * ============================================================ */
static const char *class_desc(unsigned char cls) {
    switch (cls) {
    case CLASS_USER:    return "HeliumOS 用户进程";
    case CLASS_SERVICE: return "HeliumOS 系统服务";
    case CLASS_KERNEL:  return "HeliumOS 内核进程";
    default:            return "HeliumOS 进程";
    }
}

static void draw_details(wm_client_t *c) {
    int x0 = sidebar_w();
    int w = c->cw - x0;
    int ty = TOPBAR_H + HEADER_H;
    struct tcol cols[8] = {
        { "名称", 160, 0 },
        { "PID", 56, 1 },
        { "状态", 80, 0 },
        { "用户名", 104, 0 },
        { "CPU", 56, 1 },
        { "内存", 92, 1 },
        { "体系结构", 64, 0 },
        { "描述", 0, 0 },
    };
    draw_table_header(c, x0, ty, w, cols, 8);

    int rows = (c->ch - (ty + COLHDR_H)) / ROW_H;
    if (rows < 1) rows = 1;
    int end = g_scroll + rows;
    if (end > g_leader_count) end = g_leader_count;

    for (int k = g_scroll; k < end; k++) {
        int i = g_order[k];
        int ry = ty + COLHDR_H + (k - g_scroll) * ROW_H;
        char cells[8][48];
        char *cp[8];
        for (int j = 0; j < 8; j++) cp[j] = cells[j];

        snprintf(cells[0], sizeof(cells[0]), "%s", g_proc[i].info.image);
        snprintf(cells[1], sizeof(cells[1]), "%u", g_proc[i].info.pid);
        snprintf(cells[2], sizeof(cells[2]), "%s",
                 state_cn(g_proc[i].info.state));
        char nb[32];
        const char *un = user_name(g_proc[i].info.uid, nb, sizeof(nb));
        if (ui.opt_full_name)
            snprintf(cells[3], sizeof(cells[3]), "HeliumOS\\%s", un);
        else
            snprintf(cells[3], sizeof(cells[3]), "%s", un);
        fmt_pct(cells[4], sizeof(cells[4]), g_proc[i].cpu_permille);
        fmt_mb(cells[5], sizeof(cells[5]), g_proc[i].mem_kb);
        snprintf(cells[6], sizeof(cells[6]), "x86");
        snprintf(cells[7], sizeof(cells[7]), "%s",
                 class_desc(g_proc[i].info.class));

        draw_table_row_icon(c, x0, ry, w, cols, 8,
                            (const char *const *)cp, g_proc[i].info.image,
                            g_proc[i].info.pid == g_selected_pid);
    }
    draw_scrollbar(c, c->cw - 6, ty + COLHDR_H, rows * ROW_H,
                   g_leader_count, rows, g_scroll);
}

/* ============================================================
 * 服务
 * ============================================================ */
static void draw_services(wm_client_t *c) {
    int x0 = sidebar_w();
    int w = c->cw - x0;
    int ty = TOPBAR_H + HEADER_H;
    struct tcol cols[5] = {
        { "名称", 170, 0 },
        { "PID", 60, 1 },
        { "描述", 0, 0 },
        { "状态", 84, 0 },
        { "组", 120, 0 },
    };
    draw_table_header(c, x0, ty, w, cols, 5);

    int rows = (c->ch - (ty + COLHDR_H)) / ROW_H;
    if (rows < 1) rows = 1;

    int shown = 0;
    for (int k = 0; k < g_proc_count; k++) {
        int i = g_order[k];
        if (g_proc[i].info.class != CLASS_SERVICE) continue;
        if (shown < g_scroll) { shown++; continue; }
        if (shown - g_scroll >= rows) break;
        int ry = ty + COLHDR_H + (shown - g_scroll) * ROW_H;
        char cells[5][48];
        char *cp[5];
        for (int j = 0; j < 5; j++) cp[j] = cells[j];
        snprintf(cells[0], sizeof(cells[0]), "%s", g_proc[i].info.image);
        snprintf(cells[1], sizeof(cells[1]), "%u", g_proc[i].info.pid);
        snprintf(cells[2], sizeof(cells[2]), "%s",
                 class_desc(g_proc[i].info.class));
        snprintf(cells[3], sizeof(cells[3]), "正在运行");
        snprintf(cells[4], sizeof(cells[4]), "%s",
                 g_proc[i].info.uid == 0 ? "LocalSystem" : "LocalService");
        draw_table_row_icon(c, x0, ry, w, cols, 5,
                            (const char *const *)cp, g_proc[i].info.image, 0);
        shown++;
    }
    if (shown == 0)
        draw_text(c, x0 + 16, ty + COLHDR_H + 10, "没有正在运行的服务。",
                  C_TEXT3);
}

/* ============================================================
 * 设置
 * ============================================================ */
enum {
    SET_DEFAULT_PAGE = 1,
    SET_REFRESH,
    SET_TOPMOST,
    SET_MIN_ON_USE,
    SET_HIDE_MIN,
    SET_FULL_NAME,
    SET_ALL_HISTORY,
};

static void draw_checkbox(wm_client_t *c, int x, int y, int checked) {
    if (checked) {
        draw_round_rect(c, x, y, 16, 16, 3, C_ACCENT);
        draw_line(c, x + 4, y + 8, x + 7, y + 11, 0x102030);
        draw_line(c, x + 7, y + 11, x + 12, y + 4, 0x102030);
    } else {
        draw_round_frame(c, x, y, 16, 16, 3, 0x6A6A6A, C_CARD);
    }
}

static void draw_dropdown(wm_client_t *c, int x, int y, int w,
                          const char *text) {
    draw_round_frame(c, x, y, w, 26, 4, 0x464646, 0x333333);
    draw_text_max(c, x + 10, y + 5, text, C_TEXT2, w - 34);
    icon_chevron(c, x + w - 18, y + 9, 1, C_TEXT3);
}

static void settings_card(wm_client_t *c, int x, int y, int w, int h) {
    draw_round_rect(c, x, y, w, h, 4, C_CARD);
}

static void settings_row(wm_client_t *c, int x, int y, int w,
                         const char *title, const char *sub,
                         int icon, int arg) {
    if (icon == 0) icon_settings(c, x + 14, y + 16, C_TEXT2);
    else if (icon == 1) icon_gauge(c, x + 14, y + 16, C_TEXT2);
    else if (icon == 2) icon_window(c, x + 14, y + 16, C_TEXT2);
    else if (icon == 3) icon_details(c, x + 14, y + 16, C_TEXT2);
    else icon_perf(c, x + 14, y + 16, C_TEXT2);

    draw_text(c, x + 44, y + 8, title, C_TEXT);
    if (sub) draw_text(c, x + 44, y + 26, sub, C_TEXT3);
    hit_add(x, y, w, 52, HIT_SETTING, arg);
}

static void draw_settings(wm_client_t *c) {
    int x0 = sidebar_w();
    int w = c->cw - x0;
    int x = x0 + 16;
    int cw = w - 32;
    int y = TOPBAR_H + HEADER_H + 16;

    draw_text(c, x, y, "外观", C_TEXT2);
    y += 26;
    settings_card(c, x, y, cw, 52);
    settings_row(c, x, y, cw, "应用主题", "选择要显示的应用主题", 0, 0);
    draw_dropdown(c, x + cw - 126, y + 13, 110, "深色");
    y += 52 + 12;

    draw_text(c, x, y, "常规", C_TEXT2);
    y += 26;

    settings_card(c, x, y, cw, 52);
    settings_row(c, x, y, cw, "默认起始页",
                 "指定启动任务管理器时显示的页面", 4, SET_DEFAULT_PAGE);
    draw_dropdown(c, x + cw - 126, y + 13, 110, page_short_title(ui.default_page));
    y += 52 + 6;

    settings_card(c, x, y, cw, 52);
    settings_row(c, x, y, cw, "实时更新速度",
                 "选择更新系统资源使用情况报告的频率", 1, SET_REFRESH);
    draw_dropdown(c, x + cw - 126, y + 13, 110,
                  ui.refresh_ms <= 500 ? "高" :
                  ui.refresh_ms >= 2000 ? "低" : "常规");
    y += 52 + 12;

    /* 窗口管理 */
    settings_card(c, x, y, cw, 52 + 3 * 34);
    settings_row(c, x, y, cw, "窗口管理",
                 "指定默认任务管理器窗口行为", 2, 0);
    icon_chevron(c, x + cw - 26, y + 22, 2, C_TEXT3);
    int ry = y + 52;
    draw_fill_rect(c, x + 16, ry, cw - 32, 1, C_LINE);
    for (int i = 0; i < 3; i++) {
        int yy = ry + i * 34;
        if (i) draw_fill_rect(c, x + 16, yy, cw - 32, 1, C_LINE);
        int on = i == 0 ? ui.opt_topmost :
                 i == 1 ? ui.opt_min_on_use : ui.opt_hide_min;
        draw_checkbox(c, x + 20, yy + 9, on);
        draw_text(c, x + 48, yy + 9,
                  i == 0 ? "置于顶层" :
                  i == 1 ? "使用时最小化" : "最小化时隐藏", C_TEXT2);
        hit_add(x + 16, yy, cw - 32, 34, HIT_SETTING,
                SET_TOPMOST + i);
    }
    y += 52 + 3 * 34 + 12;

    /* 其他选项 */
    settings_card(c, x, y, cw, 52 + 2 * 34);
    settings_row(c, x, y, cw, "其他选项",
                 "显示完整帐户名，显示所有进程的历史记录", 3, 0);
    icon_chevron(c, x + cw - 26, y + 22, 2, C_TEXT3);
    ry = y + 52;
    draw_fill_rect(c, x + 16, ry, cw - 32, 1, C_LINE);
    for (int i = 0; i < 2; i++) {
        int yy = ry + i * 34;
        if (i) draw_fill_rect(c, x + 16, yy, cw - 32, 1, C_LINE);
        int on = i == 0 ? ui.opt_full_name : ui.opt_all_history;
        draw_checkbox(c, x + 20, yy + 9, on);
        draw_text(c, x + 48, yy + 9,
                  i == 0 ? "显示完整帐户名" : "显示所有进程的历史记录",
                  C_TEXT2);
        hit_add(x + 16, yy, cw - 32, 34, HIT_SETTING,
                SET_FULL_NAME + i);
    }
}

/* ============================================================
 * 渲染入口
 * ============================================================ */
static void draw_toast(wm_client_t *c) {
    if (g_toast_ticks <= 0 || !g_toast[0]) return;
    int tw = text_w(g_toast);
    int w = tw + 28;
    int x = (c->cw - w) / 2;
    int y = c->ch - 48;
    draw_round_rect(c, x, y, w, 30, 6, C_TOAST);
    draw_fill_rect(c, x + 1, y, w - 2, 1, 0x3D3D3D);
    draw_text(c, x + 14, y + 7, g_toast, C_TEXT);
}

/* ============================================================
 * 进程右键菜单 / 运行新任务
 * ============================================================ */
static void kill_pid(uint32_t pid) {
    if (!pid) return;
    if ((int)pid == proc_getpid()) {
        wm_client_cleanup(&g_wm);
        proc_exit(128 + SIGKILL);
    }
    int h = proc_open(pid, PROC_TERMINATE);
    if (h < 0) { toast("无法结束该进程"); return; }
    proc_kill(h, SIGKILL);
    proc_close(h);
    char msg[64];
    snprintf(msg, sizeof(msg), "已结束进程 %u", pid);
    toast(msg);
}

static void kill_uid(uint16_t uid) {
    if (uid == g_uid) { toast("不能断开当前用户"); return; }
    int killed = 0;
    for (int i = 0; i < g_proc_count; i++) {
        if (g_proc[i].is_thread) continue;
        if (g_proc[i].info.uid != uid) continue;
        uint32_t pid = g_proc[i].info.pid;
        int h = proc_open(pid, PROC_TERMINATE);
        if (h >= 0) { proc_kill(h, SIGKILL); proc_close(h); killed++; }
    }
    char msg[64];
    snprintf(msg, sizeof(msg), "已断开用户 %u（结束 %d 个进程）", uid, killed);
    toast(msg);
}

static void ctx_add(int item, const char *label, int enabled) {
    if (g_ctx.count >= 12) return;
    g_ctx.items[g_ctx.count] = item;
    g_ctx.enabled[g_ctx.count] = enabled;
    snprintf(g_ctx.labels[g_ctx.count], sizeof(g_ctx.labels[0]), "%s", label);
    g_ctx.count++;
}

static void ctx_open_process(uint32_t pid, int is_thread, int x, int y) {
    memset(&g_ctx, 0, sizeof(g_ctx));
    g_ctx.open = 1;
    g_ctx.kind = is_thread ? 1 : 0;
    g_ctx.pid = pid;
    g_ctx.x = x; g_ctx.y = y;
    g_ctx.w = 236;
    for (int i = 0; i < g_proc_count; i++) {
        if (g_proc[i].info.pid == pid) {
            g_ctx.uid = g_proc[i].info.uid;
            break;
        }
    }

    if (is_thread) {
        ctx_add(CTX_END, "结束任务(E)", 1);
        ctx_add(CTX_DETAILS, "转到详细信息(G)", 1);
        ctx_add(CTX_PROPERTIES, "属性(I)", 1);
    } else {
        int exp = is_expanded(pid);
        ctx_add(CTX_EXPAND, exp ? "折叠(P)" : "展开(P)", 1);
        ctx_add(CTX_SWITCH, "切换到(T)", 0);
        ctx_add(CTX_END, "结束任务(E)", 1);
        ctx_add(CTX_RESOURCE, "资源值(V)", 0);
        ctx_add(CTX_FEEDBACK, "提供反馈(B)", 0);
        ctx_add(CTX_EFFICIENCY, "效能模式(M)", 0);
        ctx_add(CTX_DEBUG, "调试(D)", 0);
        ctx_add(CTX_DUMP, "创建内存转储(C)", 0);
        ctx_add(CTX_DETAILS, "转到详细信息(G)", 1);
        ctx_add(CTX_LOCATION, "打开文件所在的位置(O)", 0);
        ctx_add(CTX_SEARCH, "在线搜索(S)", 0);
        ctx_add(CTX_PROPERTIES, "属性(I)", 1);
    }
    g_ctx.h = g_ctx.count * 24 + 8;
    if (g_ctx.x + g_ctx.w > g_wm.cw) g_ctx.x = g_wm.cw - g_ctx.w;
    if (g_ctx.y + g_ctx.h > g_wm.ch) g_ctx.y = g_wm.ch - g_ctx.h;
    if (g_ctx.x < 0) g_ctx.x = 0;
    if (g_ctx.y < 0) g_ctx.y = 0;
}

static void ctx_open_user(uint16_t uid, int x, int y) {
    memset(&g_ctx, 0, sizeof(g_ctx));
    g_ctx.open = 1;
    g_ctx.kind = 2;
    g_ctx.uid = uid;
    g_ctx.x = x; g_ctx.y = y;
    g_ctx.w = 220;
    ctx_add(CTX_EXPAND, user_is_expanded(uid) ? "折叠(P)" : "展开(P)", 1);
    ctx_add(CTX_DISCONNECT, "断开连接(D)", uid != g_uid);
    ctx_add(CTX_MANAGE, "管理用户账户(M)", 1);
    g_ctx.h = g_ctx.count * 24 + 8;
    if (g_ctx.x + g_ctx.w > g_wm.cw) g_ctx.x = g_wm.cw - g_ctx.w;
    if (g_ctx.y + g_ctx.h > g_wm.ch) g_ctx.y = g_wm.ch - g_ctx.h;
    if (g_ctx.x < 0) g_ctx.x = 0;
    if (g_ctx.y < 0) g_ctx.y = 0;
}

static void ctx_execute(int item) {
    switch (item) {
    case CTX_EXPAND:
        if (g_ctx.kind == 2)
            user_set_expanded(g_ctx.uid, !user_is_expanded(g_ctx.uid));
        else
            set_expanded(g_ctx.pid, !is_expanded(g_ctx.pid));
        build_view();
        clamp_scroll();
        break;
    case CTX_END:
        kill_pid(g_ctx.pid);
        break;
    case CTX_DETAILS:
        g_selected_pid = g_ctx.pid;
        ui.page = PAGE_DETAILS;
        g_scroll = 0;
        break;
    case CTX_PROPERTIES: {
        uint32_t threads = 1;
        for (int i = 0; i < g_proc_count; i++) {
            if (g_proc[i].info.pid != g_ctx.pid) continue;
            threads = g_proc[i].thread_count ? g_proc[i].thread_count : 1;
            break;
        }
        char msg[96];
        snprintf(msg, sizeof(msg), "PID %u  UID %u  线程 %u",
                 g_ctx.pid, g_ctx.uid, threads);
        toast(msg);
        break;
    }
    case CTX_DISCONNECT:
        kill_uid(g_ctx.uid);
        break;
    case CTX_MANAGE:
        toast("此版本暂不支持管理用户账户");
        break;
    default:
        break;
    }
    g_ctx.open = 0;
}

static void draw_ctx_menu(wm_client_t *c) {
    if (!g_ctx.open) return;
    draw_round_rect(c, g_ctx.x, g_ctx.y, g_ctx.w, g_ctx.h, 4, 0x2B2B2B);
    draw_round_frame(c, g_ctx.x, g_ctx.y, g_ctx.w, g_ctx.h, 4,
                     0x4A4A4A, 0x2B2B2B);
    for (int i = 0; i < g_ctx.count; i++) {
        int y = g_ctx.y + 4 + i * 24;
        unsigned int col = g_ctx.enabled[i] ? C_TEXT : C_DISABLED;
        draw_text(c, g_ctx.x + 14, y + 4, g_ctx.labels[i], col);
    }
}

static void draw_run_dialog(wm_client_t *c) {
    if (!g_run.active) return;
    int w = 520, h = 150;
    int x = (c->cw - w) / 2;
    int y = (c->ch - h) / 2;
    draw_round_rect(c, x, y, w, h, 6, 0x2B2B2B);
    draw_round_frame(c, x, y, w, h, 6, 0x4A4A4A, 0x2B2B2B);
    draw_text_bold(c, x + 20, y + 16, "运行新任务", C_TEXT);
    draw_text(c, x + 20, y + 42, "以当前用户身份运行（不会提权）", C_TEXT3);
    draw_round_frame(c, x + 20, y + 70, w - 40, 32, 4, 0x555555, 0x1E1E1E);
    draw_text(c, x + 30, y + 78, g_run.text, C_TEXT);
    /* 光标 */
    int cx = x + 30 + text_w(g_run.text);
    draw_fill_rect(c, cx, y + 76, 1, 18, C_TEXT);
    draw_text(c, x + 20, y + 114, "回车运行，Esc 取消", C_TEXT3);
}

static int run_dialog_hit(int mx, int my) {
    int w = 520, h = 150;
    int x = (g_wm.cw - w) / 2;
    int y = (g_wm.ch - h) / 2;
    return mx >= x && mx < x + w && my >= y && my < y + h;
}

static int run_path_exists(const char *path) {
    int fd = fs_open(path, FS_O_RDONLY);
    if (fd < 0) return 0;
    fs_close(fd);
    return 1;
}

/* 按 PATH 风格目录查找可执行文件；绝对路径原样返回。 */
static const char *run_resolve(const char *cmd, char *buf, size_t cap) {
    static const char *dirs[] = {
        "SYS:/SYSTEM/BIN", "SYS:/SYSTEM/TOOLS",
        "SYS:/APPS", "SYS:/SYSTEM/DEV"
    };
    if (!cmd || !cmd[0]) return NULL;
    if (strchr(cmd, ':') || cmd[0] == '/' || cmd[0] == '\\')
        return cmd;
    for (int i = 0; i < 4; i++) {
        snprintf(buf, cap, "%s/%s", dirs[i], cmd);
        if (run_path_exists(buf)) return buf;
    }
    return NULL;
}

/* 以当前用户身份（继承凭证/令牌/会话）运行命令行。 */
static void run_task(char *cmdline) {
    char *argv[8];
    int argc = 0;
    char *p = cmdline;
    while (*p == ' ') p++;
    if (!*p) {
        toast("请输入要运行的任务");
        return;
    }
    while (*p && argc < 7) {
        while (*p == ' ') p++;
        if (!*p) break;
        argv[argc++] = p;
        while (*p && *p != ' ') p++;
        if (*p) *p++ = 0;
    }
    argv[argc] = NULL;

    char pathbuf[128];
    const char *path = run_resolve(argv[0], pathbuf, sizeof(pathbuf));
    if (!path) {
        char msg[96];
        snprintf(msg, sizeof(msg), "找不到任务：%s", argv[0]);
        toast(msg);
        return;
    }
    argv[0] = (char *)path;

    struct spawn_params sp;
    memset(&sp, 0, sizeof(sp));
    sp.size = sizeof(sp);
    sp.in_fd = SPAWN_FD_INHERIT;
    sp.out_fd = SPAWN_FD_INHERIT;
    sp.err_fd = SPAWN_FD_INHERIT;
    sp.in_pipe = -1; sp.out_pipe = -1; sp.err_pipe = -1;
    sp.in_pty = -1;  sp.out_pty = -1;  sp.err_pty = -1;
    sp.child_class = CLASS_USER;
    sp.child_caps = 0;
    sp.spawn_token = 0;     /* 继承当前用户令牌，保持相同身份 */

    int h = proc_spawn(path, argv, &sp);
    if (h < 0) {
        toast("运行失败（文件不可执行）");
        return;
    }
    proc_close(h);
    char msg[128];
    snprintf(msg, sizeof(msg), "已以当前用户身份运行：%s", path);
    toast(msg);
}

static void render(wm_client_t *c) {
    if (!c->pixels) return;
    g_hit_count = 0;

    draw_fill_rect(c, 0, 0, c->cw, c->ch, C_BG);
    draw_topbar(c);
    draw_sidebar(c);
    draw_page_header(c);

    switch (ui.page) {
    case PAGE_PROCESSES:   draw_processes(c);   break;
    case PAGE_PERFORMANCE: draw_perf_page(c);   break;
    case PAGE_HISTORY:     draw_history(c);     break;
    case PAGE_STARTUP:     draw_startup(c);     break;
    case PAGE_USERS:       draw_users(c);       break;
    case PAGE_DETAILS:     draw_details(c);     break;
    case PAGE_SERVICES:    draw_services(c);    break;
    case PAGE_SETTINGS:    draw_settings(c);    break;
    default: break;
    }

    draw_toast(c);
    draw_ctx_menu(c);
    draw_run_dialog(c);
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

    if (g_wm.shm_map)
        sys_munmap((unsigned int)g_wm.shm_map, shm_total_size(g_wm.cw, g_wm.ch));
    sys_shm_unlink(g_wm.shm_name);

    strncpy(g_wm.shm_name, new_shm_name, sizeof(g_wm.shm_name) - 1);
    g_wm.shm_id = new_shm_id;
    g_wm.shm_map = (unsigned int *)new_addr;
    g_wm.shm = (struct shm_hdr *)new_addr;
    g_wm.pixels = (unsigned int *)(new_addr + SHM_HDR_SIZE);
    g_wm.cw = (int)new_cw;
    g_wm.ch = (int)new_ch;

    g_wm.shm->counter = 0;
    g_wm.shm->counter_pad = 0;
    g_wm.shm->cur_x0 = SHM_DIRTY_EMPTY; g_wm.shm->cur_y0 = 0;
    g_wm.shm->cur_x1 = 0;               g_wm.shm->cur_y1 = 0;
    g_wm.shm->pub_x0 = SHM_DIRTY_EMPTY; g_wm.shm->pub_y0 = 0;
    g_wm.shm->pub_x1 = 0;               g_wm.shm->pub_y1 = 0;

    render(&g_wm);
    publish_dirty(&g_wm);
}

/* ============================================================
 * 键盘
 * ============================================================ */
static void search_commit(void) {
    build_view();
    clamp_scroll();
    g_scroll = 0;
}

static int dispatch_plain_key(uint8_t b, int *redraw) {
    if (g_run.active) {
        if (b == 8 || b == 127) {
            if (g_run.len > 0) {
                g_run.text[--g_run.len] = 0;
                *redraw = 1;
            }
            return 0;
        }
        if (b == 13) {
            g_run.active = 0;
            run_task(g_run.text);
            *redraw = 1;
            return 0;
        }
        if (b >= 32 && b < 127 &&
            g_run.len < (int)sizeof(g_run.text) - 1) {
            g_run.text[g_run.len++] = (char)b;
            g_run.text[g_run.len] = 0;
            *redraw = 1;
        }
        return 0;
    }

    if (ui.search_active) {
        if (b == 8 || b == 127) {
            if (ui.search_len > 0) {
                ui.search[--ui.search_len] = 0;
                search_commit();
                *redraw = 1;
            }
            return 0;
        }
        if (b == 13) {
            ui.search_active = 0;
            *redraw = 1;
            return 0;
        }
        if (b >= 32 && b < 127 &&
            ui.search_len < (int)sizeof(ui.search) - 1) {
            ui.search[ui.search_len++] = (char)b;
            ui.search[ui.search_len] = 0;
            search_commit();
            *redraw = 1;
        }
        return 0;
    }

    switch (b) {
    case 'q': case 'Q':
        return -1;
    case 'p': case 'P':
        if (ui.page != PAGE_PROCESSES) {
            ui.page = PAGE_PROCESSES;
            g_scroll = 0;
            *redraw = 1;
        }
        return 0;
    case 'v': case 'V':
        if (ui.page != PAGE_PERFORMANCE) {
            ui.page = PAGE_PERFORMANCE;
            g_scroll = 0;
            *redraw = 1;
        }
        return 0;
    case 'k': case 'K':
    case 'x': case 'X':
        kill_selected();
        *redraw = 1;
        return 0;
    case 'r': case 'R':
        refresh_procs();
        *redraw = 1;
        return 0;
    default:
        return 0;
    }
}

static void move_selection(int delta) {
    int idx = selected_view_index();
    if (idx < 0) idx = 0;
    else idx += delta;
    if (idx < 0) idx = 0;
    if (idx >= g_view_count) idx = g_view_count - 1;
    if (idx < 0) return;
    if (g_view[idx].header) idx += (delta > 0 ? 1 : -1);
    if (idx < 0 || idx >= g_view_count) return;
    if (g_view[idx].header) return;
    g_selected_pid = g_proc[g_view[idx].proc].info.pid;
    ensure_visible();
}

static int dispatch_csi_final(char b, int *redraw) {
    switch (b) {
    case 'A':
        move_selection(-1);
        *redraw = 1;
        return 0;
    case 'B':
        move_selection(1);
        *redraw = 1;
        return 0;
    case 'H':
        if (g_view_count > 0) {
            int i = 0;
            if (g_view[i].header) i++;
            if (i < g_view_count) {
                g_selected_pid = g_proc[g_view[i].proc].info.pid;
                ensure_visible();
                *redraw = 1;
            }
        }
        return 0;
    case 'F':
        if (g_view_count > 0) {
            int i = g_view_count - 1;
            if (g_view[i].header) i--;
            if (i >= 0) {
                g_selected_pid = g_proc[g_view[i].proc].info.pid;
                ensure_visible();
                *redraw = 1;
            }
        }
        return 0;
    case 'C': case 'D':
    default:
        return 0;
    }
}

static int dispatch_csi_tilde(int num, int *redraw) {
    int page = list_rows() - 1;
    if (page < 1) page = 1;
    switch (num) {
    case 5:
        move_selection(-page);
        *redraw = 1;
        return 0;
    case 6:
        move_selection(page);
        *redraw = 1;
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
        return 0;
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

/* 返回 1 表示需要重绘，-1 表示退出 */
static int esc_tick(void) {
    if (g_esc.state == ESC_NONE) return 0;
    if (++g_esc.idle_frames < ESC_TIMEOUT_FRAMES) return 0;

    int was_wait = (g_esc.state == ESC_WAIT);
    esc_reset();
    if (!was_wait) return 0;

    if (g_run.active) {
        g_run.active = 0;
        return 1;
    }
    if (g_ctx.open) {
        g_ctx.open = 0;
        return 1;
    }
    if (ui.search_active || ui.search[0]) {
        ui.search_active = 0;
        ui.search[0] = 0;
        ui.search_len = 0;
        search_commit();
        return 1;
    }
    g_selected_pid = 0;
    return 1;
}

/* ============================================================
 * 鼠标
 * ============================================================ */
static void toggle_setting(int id) {
    switch (id) {
    case SET_DEFAULT_PAGE:
        ui.default_page = (ui.default_page + 1) % PAGE_COUNT;
        break;
    case SET_REFRESH:
        if (ui.refresh_ms <= 500) ui.refresh_ms = 1000;
        else if (ui.refresh_ms < 2000) ui.refresh_ms = 2000;
        else ui.refresh_ms = 500;
        break;
    case SET_TOPMOST:     ui.opt_topmost = !ui.opt_topmost; break;
    case SET_MIN_ON_USE:  ui.opt_min_on_use = !ui.opt_min_on_use; break;
    case SET_HIDE_MIN:    ui.opt_hide_min = !ui.opt_hide_min; break;
    case SET_FULL_NAME:   ui.opt_full_name = !ui.opt_full_name; break;
    case SET_ALL_HISTORY: ui.opt_all_history = !ui.opt_all_history; break;
    default: break;
    }
}

static int do_button(int action) {
    switch (action) {
    case BTN_END:
        kill_selected();
        return 1;
    case BTN_RUN:
        g_ctx.open = 0;
        g_run.active = 1;
        g_run.len = 0;
        g_run.text[0] = 0;
        return 1;
    default:
        return 0;
    }
}

static int row_area_y(void) {
    return TOPBAR_H + HEADER_H + COLHDR_H;
}

/* 表头分隔线命中：0 名称/状态 1 状态/CPU 2 CPU/内存 3 内存/磁盘 */
static int header_sep_hit(int mx, int my, int *which) {
    if (ui.page != PAGE_PROCESSES) return 0;
    int x0 = sidebar_w();
    int hy = TOPBAR_H + HEADER_H;
    if (my < hy || my >= hy + COLHDR_H || mx < x0) return 0;
    struct pcol pc;
    proc_cols(x0, g_wm.cw - x0, &pc);
    int seps[4] = { pc.state_x, pc.cpu_x, pc.mem_x, pc.disk_x };
    for (int i = 0; i < 4; i++) {
        if (mx >= seps[i] - 4 && mx <= seps[i] + 4) {
            *which = i;
            return 1;
        }
    }
    return 0;
}

/* 用户页行命中：用户行或展开后的进程行。 */
static int users_page_hit(int my, uint16_t *uid, uint32_t *pid,
                          int *is_user_row) {
    struct user_row rows[16];
    int n = users_collect(rows, 16);
    int ry = TOPBAR_H + HEADER_H + COLHDR_H;
    for (int i = 0; i < n; i++) {
        if (my >= ry && my < ry + ROW_H) {
            *uid = rows[i].uid;
            *pid = 0;
            *is_user_row = 1;
            return 1;
        }
        ry += ROW_H;
        if (user_is_expanded(rows[i].uid)) {
            for (int k = 0; k < g_leader_count; k++) {
                int pi = g_order[k];
                if (g_proc[pi].info.uid != rows[i].uid) continue;
                if (my >= ry && my < ry + ROW_H) {
                    *uid = rows[i].uid;
                    *pid = g_proc[pi].info.pid;
                    *is_user_row = 0;
                    return 1;
                }
                ry += ROW_H;
            }
        }
    }
    return 0;
}

static int handle_mouse_event(const struct wm_event *ev) {
    int mx = ev->x, my = ev->y;

    if (ev->type == WM_EV_MOUSE_MOVE) {
        if (g_drag_col >= 0) {
            int nw = g_drag_start_w + (mx - g_drag_start_x);
            switch (g_drag_col) {
            case 0: if (nw < 120) nw = 120; g_col_name_w = nw;  break;
            case 1: if (nw < 60)  nw = 60;  g_col_state_w = nw; break;
            case 2: if (nw < 60)  nw = 60;  g_col_cpu_w = nw;   break;
            case 3: if (nw < 60)  nw = 60;  g_col_mem_w = nw;   break;
            default: break;
            }
            return 1;
        }
        return 0;
    }

    if (ev->type == WM_EV_MOUSE_UP) {
        if (g_drag_col >= 0) {
            g_drag_col = -1;
            return 1;
        }
        return 0;
    }

    if (ev->type == WM_EV_WHEEL) {
        if (mx < sidebar_w()) return 0;
        int delta = (int)ev->code > 0 ? -3 : 3;
        int rows = list_rows();
        int total = g_view_count;
        if (ui.page == PAGE_HISTORY) total = g_hist_count;
        else if (ui.page == PAGE_DETAILS) total = g_leader_count;
        else if (ui.page == PAGE_USERS) total = g_proc_count;
        g_scroll += delta;
        int max = total - rows;
        if (max < 0) max = 0;
        if (g_scroll > max) g_scroll = max;
        if (g_scroll < 0) g_scroll = 0;
        return 1;
    }

    if (ev->type != WM_EV_MOUSE_DOWN) return 0;

    /* ---- 右键：进程/线程/用户上下文菜单 ---- */
    if (ev->code & WM_BTN_RIGHT) {
        if (g_ctx.open) {
            g_ctx.open = 0;
            return 1;
        }
        int rows_y = row_area_y();
        if (ui.page == PAGE_PROCESSES && my >= rows_y && mx >= sidebar_w()) {
            int rows = list_rows();
            int rel = (my - rows_y) / ROW_H;
            int idx = g_scroll + rel;
            if (rel >= rows || idx < 0 || idx >= g_view_count) return 0;
            struct view_row *v = &g_view[idx];
            if (v->header) return 0;
            struct proc_row *p = &g_proc[v->proc];
            g_selected_pid = p->info.pid;
            ctx_open_process(p->info.pid, p->is_thread, mx, my);
            return 1;
        }
        if (ui.page == PAGE_USERS) {
            uint16_t uid;
            uint32_t pid;
            int is_user_row;
            if (!users_page_hit(my, &uid, &pid, &is_user_row)) return 0;
            g_selected_uid = uid;
            g_selected_pid = pid;
            if (is_user_row) {
                ctx_open_user(uid, mx, my);
            } else {
                ctx_open_process(pid, 0, mx, my);
                g_ctx.uid = uid;
            }
            return 1;
        }
        return 0;
    }

    if (!(ev->code & WM_BTN_LEFT)) return 0;

    /* ---- 菜单已打开：优先处理菜单点击 ---- */
    if (g_ctx.open) {
        if (mx >= g_ctx.x && mx < g_ctx.x + g_ctx.w &&
            my >= g_ctx.y && my < g_ctx.y + g_ctx.h) {
            int idx = (my - g_ctx.y - 4) / 24;
            if (idx >= 0 && idx < g_ctx.count && g_ctx.enabled[idx])
                ctx_execute(g_ctx.items[idx]);
        } else {
            g_ctx.open = 0;
        }
        return 1;
    }

    /* ---- 运行新任务对话框 ---- */
    if (g_run.active) {
        if (!run_dialog_hit(mx, my)) g_run.active = 0;
        return 1;
    }

    int hit = hit_test(mx, my);
    if (hit >= 0) {
        struct hit *h = &g_hits[hit];
        switch (h->action) {
        case HIT_HAMBURGER:
            ui.sidebar_full = !ui.sidebar_full;
            return 1;
        case HIT_NAV:
            if (ui.page != h->arg) {
                ui.page = h->arg;
                g_scroll = 0;
            }
            ui.search_active = 0;
            return 1;
        case HIT_SEARCH:
            ui.search_active = 1;
            return 1;
        case HIT_BTN:
            if (h->arg >= 0 && h->arg < g_btn_count)
                return do_button(g_btns[h->arg].action);
            return 0;
        case HIT_PERF_CARD:
            ui.perf_kind = h->arg;
            return 1;
        case HIT_SETTING:
            toggle_setting(h->arg);
            return 1;
        case HIT_LINK:
            if (h->arg == 1) {
                g_hist_count = 0;
                toast("已删除使用情况历史记录");
            }
            return 1;
        default:
            break;
        }
    }

    ui.search_active = 0;

    /* ---- 表头分隔线拖动（调整列距） ---- */
    int which;
    if (header_sep_hit(mx, my, &which)) {
        struct pcol pc;
        proc_cols(sidebar_w(), g_wm.cw - sidebar_w(), &pc);
        g_drag_col = which;
        g_drag_start_x = mx;
        g_drag_start_w = which == 0 ? pc.name_w :
                         which == 1 ? pc.state_w :
                         which == 2 ? pc.cpu_w : pc.mem_w;
        return 1;
    }

    int rows_y = row_area_y();
    if (my >= rows_y && mx >= sidebar_w() && ui.page == PAGE_PROCESSES) {
        int rows = list_rows();
        int idx = g_scroll + (my - rows_y) / ROW_H;
        if ((my - rows_y) / ROW_H >= rows) return 0;
        if (idx < 0 || idx >= g_view_count) return 0;
        struct view_row *v = &g_view[idx];
        if (v->header) return 0;
        struct proc_row *p = &g_proc[v->proc];
        int ind = v->depth * 18;
        int chev_x = sidebar_w() + 10 + ind;
        int expandable = p->has_children || p->thread_count > 1;
        if (!p->is_thread && expandable &&
            mx >= chev_x - 4 && mx <= chev_x + 14) {
            set_expanded(p->info.pid, !is_expanded(p->info.pid));
            build_view();
            clamp_scroll();
            return 1;
        }
        g_selected_pid = p->info.pid;
        return 1;
    }

    if (my >= rows_y && mx >= sidebar_w() && ui.page == PAGE_USERS) {
        uint16_t uid;
        uint32_t pid;
        int is_user_row;
        if (!users_page_hit(my, &uid, &pid, &is_user_row)) return 0;
        g_selected_uid = uid;
        g_selected_pid = pid;
        if (is_user_row && mx >= sidebar_w() + 2 && mx <= sidebar_w() + 26) {
            user_set_expanded(uid, !user_is_expanded(uid));
            return 1;
        }
        return 1;
    }

    if (my >= rows_y && mx >= sidebar_w() && ui.page == PAGE_DETAILS) {
        int rows = list_rows();
        int idx = g_scroll + (my - rows_y) / ROW_H;
        if ((my - rows_y) / ROW_H >= rows) return 0;
        if (idx >= 0 && idx < g_leader_count) {
            g_selected_pid = g_proc[g_order[idx]].info.pid;
            return 1;
        }
        return 0;
    }

    return 0;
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
    printf("%-6s %-6s %-5s %-3s %s\n", "PID", "PPID", "CLASS", "ST", "IMAGE");
    for (int i = 0; i < n; i++) {
        struct proc_info p;
        if (proc_query(pids[i], &p) != 0) continue;
        printf("%-6u %-6u %-5s %-3s %s\n",
               p.pid, p.creator_pid,
               class_name(p.class), state_name(p.state), p.image);
    }
    fflush(stdout);
}

int main(void) {
    int screen_w = 1024, screen_h = 768;
    const char *env;
    if ((env = getenv("SCREEN_W")) != NULL) {
        int v = atoi(env);
        if (v > 320) screen_w = v;
    }
    if ((env = getenv("SCREEN_H")) != NULL) {
        int v = atoi(env);
        if (v > 240) screen_h = v;
    }
    if ((env = getenv("MEM_TOTAL_MB")) != NULL) {
        int v = atoi(env);
        if (v > 16) g_mem_total_kb = (uint32_t)v * 1024u;
    }
    if ((env = getenv("USER")) != NULL && env[0]) {
        strncpy(g_user, env, sizeof(g_user) - 1);
        g_user[sizeof(g_user) - 1] = 0;
    }
    struct task_cred_info cred;
    if (getcred(&cred) == 0) g_uid = cred.uid;
    g_selected_uid = g_uid;

    int win_w = WIN_W_DEF;
    int win_h = WIN_H_DEF;
    if (win_w > screen_w - 24) win_w = screen_w - 24;
    if (win_h > screen_h - 56) win_h = screen_h - 56;
    if (win_w < WIN_W_MIN) win_w = WIN_W_MIN;
    if (win_h < WIN_H_MIN) win_h = WIN_H_MIN;
    int win_x = (screen_w - win_w) / 2;
    int win_y = (screen_h - win_h - 56) / 2;   /* 让出 dock 与标题栏 */
    if (win_x < 0) win_x = 0;
    if (win_y < 0) win_y = 0;

    wm_font_load();
    cpu_probe();

    struct rtc_time rt;
    if (rtc_get_time(&rt) == 0)
        snprintf(g_since_text, sizeof(g_since_text),
                 "自 %04u/%u/%u %02u:%02u 以来，", rt.year, rt.month, rt.day,
                 rt.hour, rt.minute);
    else
        snprintf(g_since_text, sizeof(g_since_text), "自本次启动以来，");

    if (wm_client_init(&g_wm, win_w, win_h, win_x, win_y, "任务管理器") < 0) {
        fprintf(stderr, "taskmgr: no WM, using console fallback\n");
        console_fallback();
        return 0;
    }

    snprintf(g_toast, sizeof(g_toast), "");
    g_toast_ticks = 0;
    render(&g_wm);
    publish_dirty(&g_wm);

    refresh_procs();
    build_view();
    ui.page = ui.default_page;

    cpu_measure_speed();
    render(&g_wm);
    publish_dirty(&g_wm);

    uint64_t frame_ms = 0;
    uint64_t last_tsc = rdtsc_now();

    while (!ui.quit) {
        struct wm_event ev;
        while (g_wm.ev_rd >= 0 &&
               pipe_avail(g_wm.ev_rd) >= (int)sizeof(ev)) {
            int got = pipe_read(g_wm.ev_rd, &ev, sizeof(ev));
            if (got != (int)sizeof(ev)) break;

            switch (ev.type) {
            case WM_EV_KEY: {
                int redraw = 0;
                int r = feed_key_byte((uint8_t)ev.code, &redraw);
                if (r < 0) { ui.quit = 1; break; }
                if (redraw) render(&g_wm);
                break;
            }
            case WM_EV_RESIZE:
                handle_resize(ev.code, ev.extra);
                break;
            case WM_EV_MOUSE_DOWN:
            case WM_EV_MOUSE_UP:
            case WM_EV_MOUSE_MOVE:
            case WM_EV_WHEEL:
                if (handle_mouse_event(&ev)) render(&g_wm);
                break;
            case WM_EV_CLOSE_REQUEST:
                ui.quit = 1;
                break;
            default:
                break;
            }
            if (ui.quit) break;
        }
        if (ui.quit) break;

        int er = esc_tick();
        if (er < 0) { ui.quit = 1; break; }
        if (er > 0) render(&g_wm);

        sys_sleep_ms(FRAME_MS);
        frame_ms += FRAME_MS;
        uint64_t elapsed_ms = frame_ms;
        if (g_tsc_hz) {
            uint64_t now = rdtsc_now();
            elapsed_ms = (now - last_tsc) * 1000u / g_tsc_hz;
        }
        if (elapsed_ms >= (uint64_t)ui.refresh_ms) {
            frame_ms = 0;
            last_tsc = rdtsc_now();
            refresh_procs();
            build_view();
            clamp_scroll();
            if (g_toast_ticks > 0) g_toast_ticks--;
            render(&g_wm);
        }

        publish_dirty(&g_wm);
    }

    wm_client_cleanup(&g_wm);
    return 0;
}

