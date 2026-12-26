/* wm — 窗口管理器（Desktop 版） */
#include "syscall.h"
#include "errno.h"
#include "stdio.h"
#include "string.h"
#include <stdint.h>
#include "signal.h"
#include "wm_proto.h"
#include "wm_theme.h"
#include "wm_font.h"
#include "unicode_font.h"
#include "shm_layout.h"
#include "libdraw/draw.h"
#include "libdraw/cmd.h"
#include "libdraw/backend.h"

static void mouse_restore(void);
static void mouse_draw(void);

/* ==================== 屏幕 ==================== */
static unsigned int *g_fb;
static unsigned int *g_back;
static unsigned int *g_scratch;                /* 半透明窗口离屏合成 */
static unsigned int *g_drag_layer;             /* 拖动缓存（预乘 ARGB） */
static unsigned int  g_W, g_H, g_pitch_px;
static struct window *g_dragging = NULL;
static int g_no_present = 0;

/* 拖动图层缓存：拖动开始时把"外框装饰 + 客户区内容"按各自 alpha 预乘成
 * 一张 ARGB 图层，拖动过程中每个位置只做一次 src-over 混合。
 * mmap 失败时保持 NULL，自动退回逐帧完整重绘。 */
static int  g_dc_valid;
static struct window *g_dc_win;
static int  g_dc_ox, g_dc_oy;                  /* 烘焙时的窗口原点 */
static int  g_dc_x0, g_dc_y0, g_dc_x1, g_dc_y1;/* 图层有效区（屏幕坐标） */
static int  g_dc_w, g_dc_h, g_dc_cw, g_dc_ch;
static uint32_t g_dc_alpha, g_dc_calpha;

static void drag_cache_invalidate(void) {
    g_dc_valid = 0;
    g_dc_win = NULL;
}

/* 交互式缩放状态 */
static struct window *g_resizing = NULL;
static int g_rz_edge;
static int g_rz_mx, g_rz_my;
static int g_rz_x, g_rz_y, g_rz_w, g_rz_h;

/* virtio-gpu 脏区：一次循环内收集最多 8 个矩形，最后统一提交。
 * 不能把所有脏区合并成一个包围盒——例如光标在角落、应用在另一角
 * 刷新时，会退化成整屏传输。 */
#define MAX_DIRTY_RECTS 8
static struct fb_dirty_rect g_dirty[MAX_DIRTY_RECTS];
static int g_dirty_n = 0;

static int rect_area(const struct fb_dirty_rect *r) {
    return (r->x1 - r->x0) * (r->y1 - r->y0);
}

static void mark_flush(int x0, int y0, int x1, int y1) {
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)g_W) x1 = (int)g_W;
    if (y1 > (int)g_H) y1 = (int)g_H;
    if (x1 <= x0 || y1 <= y0) return;

    struct fb_dirty_rect nr;
    nr.x0 = x0; nr.y0 = y0; nr.x1 = x1; nr.y1 = y1;

    int best = -1, best_grow = 0;
    for (int i = 0; i < g_dirty_n; i++) {
        struct fb_dirty_rect *r = &g_dirty[i];
        int ux0 = r->x0 < x0 ? r->x0 : x0;
        int uy0 = r->y0 < y0 ? r->y0 : y0;
        int ux1 = r->x1 > x1 ? r->x1 : x1;
        int uy1 = r->y1 > y1 ? r->y1 : y1;
        int grow = (ux1 - ux0) * (uy1 - uy0) - rect_area(r) - rect_area(&nr);

        /* 重叠或相邻的矩形合并几乎不增加面积。 */
        if (grow <= 4096) {
            r->x0 = ux0; r->y0 = uy0;
            r->x1 = ux1; r->y1 = uy1;
            return;
        }
        if (best < 0 || grow < best_grow) { best = i; best_grow = grow; }
    }

    if (g_dirty_n < MAX_DIRTY_RECTS) {
        g_dirty[g_dirty_n++] = nr;
        return;
    }

    struct fb_dirty_rect *r = &g_dirty[best];
    if (r->x0 > x0) r->x0 = x0;
    if (r->y0 > y0) r->y0 = y0;
    if (r->x1 < x1) r->x1 = x1;
    if (r->y1 < y1) r->y1 = y1;
}

static int g_clip_x0, g_clip_y0, g_clip_x1, g_clip_y1;

static void set_clip(int x0, int y0, int x1, int y1) {
    g_clip_x0 = x0; g_clip_y0 = y0;
    g_clip_x1 = x1; g_clip_y1 = y1;
}

static void reset_clip(void) {
    g_clip_x0 = 0; g_clip_y0 = 0;
    g_clip_x1 = (int)g_W; g_clip_y1 = (int)g_H;
}

static void put_pixel_buf(unsigned int *buf, int x, int y, unsigned int rgb) {
    if (x < 0 || y < 0 || x >= (int)g_W || y >= (int)g_H) return;
    if (x < g_clip_x0 || y < g_clip_y0 || x >= g_clip_x1 || y >= g_clip_y1) return;
    buf[y * g_pitch_px + x] = rgb;
}

/* 装饰填充统一走 libdraw：直通 RGB 表面按 opaque 目标包装，
 * clip 沿用 WM 自己的 g_clip_*，像素结果与原来的手写循环一致。 */
static void fill_rect_buf(unsigned int *buf, int x, int y, int w, int h,
                           unsigned int rgb) {
    struct draw_target t;
    draw_target_init_legacy(&t, buf, (int)g_W, (int)g_H, (int)g_pitch_px);
    t.clip[0][0] = g_clip_x0;
    t.clip[0][1] = g_clip_y0;
    t.clip[0][2] = g_clip_x1;
    t.clip[0][3] = g_clip_y1;
    draw_fill_rect(&t, x, y, w, h, draw_opaque(rgb));
}

/* 上屏统一走渲染后端：CPU 后端做行拷贝 + 脏区提交，
 * 将来的 GPU 后端只需要换掉 present/flush 实现，WM 不用改。 */
static void blit_back_to_fb(int x0, int y0, int x1, int y1) {
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)g_W) x1 = (int)g_W;
    if (y1 > (int)g_H) y1 = (int)g_H;
    if (x1 <= x0 || y1 <= y0) return;

    const struct draw_backend *b = draw_backend_current();
    b->present(g_back, g_fb, (int)g_pitch_px, x0, y0, x1, y1);
    b->flush(x0, y0, x1, y1);
}

/* 在合成缓冲内整体搬移一个矩形（窗口拖动时使用）。
 * 逐行 memmove 处理水平重叠，按移动方向选择行序处理垂直重叠。 */
static void move_rect_back(int sx, int sy, int w, int h, int dx, int dy) {
    if (!w || !h || (!dx && !dy)) return;
    if (w > (int)g_W + 2048) w = (int)g_W + 2048;
    if (h > (int)g_H + 1536) h = (int)g_H + 1536;

    int y_from, y_to, y_step;
    if (dy > 0) { y_from = h - 1; y_to = -1; y_step = -1; }
    else        { y_from = 0;     y_to = h;  y_step = 1;  }

    for (int yy = y_from; yy != y_to; yy += y_step) {
        int syy = sy + yy;
        int dyy = syy + dy;
        if (syy < 0 || syy >= (int)g_H) continue;
        if (dyy < 0 || dyy >= (int)g_H) continue;

        int i0 = 0, i1 = w;
        if (sx + i0 < 0) i0 = -sx;
        if (sx + i1 > (int)g_W) i1 = (int)g_W - sx;
        if (sx + dx + i0 < 0 && -sx - dx > i0) i0 = -sx - dx;
        if (sx + dx + i1 > (int)g_W && (int)g_W - sx - dx < i1)
            i1 = (int)g_W - sx - dx;
        if (i1 <= i0) continue;

        memmove(g_back + dyy * g_pitch_px + sx + dx + i0,
                g_back + syy * g_pitch_px + sx + i0,
                (i1 - i0) * 4);
    }
}

/* ==================== 窗口 ==================== */

#define MAX_WINDOWS      8
#define CTRL_BTN_SIZE    16
#define CTRL_BTN_GAP     4
#define CTRL_BTN_MARGIN  4

/* 边框缩放：命中区域从窗口边缘向内延伸的像素数。 */
#define RESIZE_GRIP      5
#define RZ_LEFT          1
#define RZ_RIGHT         2
#define RZ_TOP           4
#define RZ_BOTTOM        8

struct window {
    uint32_t id;                    /* 稳定窗口 ID，不复用 slot 编号 */
    int used;
    int kind;
    int x, y, w, h;
    char title[32];
    int z;

    int cw, ch;

    int owner_pid;
    uint32_t owner_session;         /* 创建时记录，用于按会话过滤显示 */
    char shm_name[32];

    int shm_idx;
    unsigned int *pixels;
    volatile uint32_t *counter;         /* 跨进程同步，必须 volatile */
    uint32_t last_seen;
    struct shm_hdr *shm;

    unsigned int map_addr;
    unsigned int map_size;

    int event_w;
    int minimized;
    int maximized;
    int restore_x, restore_y, restore_w, restore_h;
    /* 外框尺寸改变后等待应用重建 shm 的客户区尺寸。
     * 应用可能正忙（例如加载模型）而暂时不处理事件，单次 WM_EV_RESIZE
     * 一旦被错过，外框与内容就会永久不一致（多余区域被填黑）。
     * 主循环会周期性重发，直到应用用 WM_REQ_RESIZE 回应。 */
    int rz_pending_cw, rz_pending_ch;
    uint32_t rz_tick;
    int rz_tries;
    uint32_t min_w, min_h, max_w, max_h;
    int closing;
    uint32_t close_tick;
    uint32_t cursor;
    int cmd_mode;                       /* 1 = 客户区用绘制命令列表 */
    struct draw_cmd_list *cmds;
    uint32_t alpha;                     /* 外框（标题栏/边框）不透明度 */
    uint32_t content_alpha;             /* 客户区不透明度，可与外框不同 */
    int tab_seq;                        /* 同组 tab 顺序号，越小越靠左 */
    char ev_name[32];                   /* WM 重启后重新打开 event pipe */
};

/* ---------- WM 状态快照（跨 WM 进程重启） ---------- */

#define WM_STATE_NAME   "wm-state"
#define WM_STATE_MAGIC  0x574D5354u
/* 4: 垂直外框高度改为 TITLE_H + BORDER（去掉客户区下方多算的 2px） */
#define WM_STATE_VERSION 4u

struct wm_state_entry {
    uint32_t used;
    uint32_t id;
    uint32_t kind;
    int32_t  x, y, w, h;
    int32_t  cw, ch;
    uint32_t owner_pid;
    uint32_t minimized;
    uint32_t maximized;
    uint32_t z;
    uint32_t cursor;
    uint32_t alpha;
    uint32_t content_alpha;
    uint32_t cmd_mode;
    int32_t  tab_seq;
    char     shm_name[32];
    char     ev_name[32];
    char     title[32];
};

struct wm_state {
    uint32_t magic;
    uint32_t version;
    uint32_t count;
    struct wm_state_entry entries[MAX_WINDOWS];
};

static struct wm_state *g_wm_state = NULL;

static int g_inbox_rd = -1;
static int g_tab_seq = 1;
#define TAB_W 96
#define TAB_GAP 2
static struct window g_wins[MAX_WINDOWS];
static int g_next_z = 1;
static uint32_t g_next_win_id = 1;
#define WM_EVENT_PIPE_CAP 4096
static struct window *g_mouse_entered = NULL;

static struct window *g_mouse_down_win[3] = { NULL, NULL, NULL };
static uint32_t g_btn_state = 0;
static uint32_t g_mods = 0;

static struct window *g_focus = NULL;
static uint32_t g_wm_tick = 0;

static int window_can_focus(const struct window *w) {
    return w && (w->kind == WM_KIND_NORMAL || w->kind == WM_KIND_LOGIN);
}

/* ---------- 窗口坐标 ---------- */

static int cli_x(struct window *w) {
    return w->kind == WM_KIND_NORMAL ? w->x + BORDER : w->x;
}
static int cli_y(struct window *w) {
    return w->kind == WM_KIND_NORMAL ? w->y + TITLE_H : w->y;
}
static int cli_w(struct window *w) { return w->cw; }
static int cli_h(struct window *w) { return w->ch; }

/* ---------- 事件发送 ---------- */

static void send_event(struct window *w, uint32_t type, uint32_t code,
                       int x, int y, uint32_t extra) {
    if (!w || w->event_w < 0) return;

    if (type == WM_EV_MOUSE_MOVE && pipe_avail(w->event_w) > 512)
        return;
    if (pipe_avail(w->event_w) + (int)sizeof(struct wm_event) > WM_EVENT_PIPE_CAP)
        return;

    struct wm_event ev;
    ev.type = type;
    ev.code = code;
    ev.x = x;
    ev.y = y;
    ev.extra = extra;
    pipe_write(w->event_w, &ev, sizeof(ev));
}

/* 通知应用新的客户区尺寸；应用未回应前由主循环重试。 */
static void request_client_resize(struct window *w, int cw, int ch) {
    if (!w || w->event_w < 0) return;
    w->rz_pending_cw = cw;
    w->rz_pending_ch = ch;
    w->rz_tick = g_wm_tick;
    w->rz_tries = 0;
    send_event(w, WM_EV_RESIZE, (uint32_t)cw, 0, 0, (uint32_t)ch);
}

/* ---------- 焦点 ---------- */

static void set_focus(struct window *w) {
    if (w && !window_can_focus(w)) w = NULL;
    if (g_focus == w) return;
    if (window_can_focus(g_focus))
        send_event(g_focus, WM_EV_FOCUS_OUT, 0, 0, 0, 0);
    g_focus = w;
    if (window_can_focus(w))
        send_event(w, WM_EV_FOCUS_IN, 0, 0, 0, 0);
}

/* ---------- 悬停进入/离开 ---------- */

static void update_mouse_entered(struct window *target, int mx, int my) {
    if (target == g_mouse_entered) return;
    if (g_mouse_entered)
        send_event(g_mouse_entered, WM_EV_MOUSE_LEAVE, 0, 0, 0, 0);
    g_mouse_entered = target;
    if (target) {
        int cx = mx - cli_x(target);
        int cy = my - cli_y(target);
        send_event(target, WM_EV_MOUSE_ENTER, 0, cx, cy, g_mods);
    }
}

/* ---------- 窗口内容 blit ---------- */

/* alpha 语义：0 与 255 都表示不透明（兼容旧客户端传 0 关闭透明），
 * 1..254 为实际混合系数。 */
static unsigned int eff_alpha(uint32_t a) {
    if (a == 0 || a >= 255) return 255;
    return a;
}

static void shm_clear_pub(struct window *w) {
    if (!w || !w->shm) return;
    w->shm->pub_x0 = SHM_DIRTY_EMPTY;
    w->shm->pub_y0 = 0;
    w->shm->pub_x1 = 0;
    w->shm->pub_y1 = 0;
}

/* 用指定 alpha 把一个纯色矩形混合到缓冲区（用于半透明黑底）。 */
static void blend_rect_buf(unsigned int *buf, int x, int y, int w, int h,
                           unsigned int rgb, unsigned int a) {
    int x0 = x, y0 = y, x1 = x + w, y1 = y + h;
    if (x0 < g_clip_x0) x0 = g_clip_x0;
    if (y0 < g_clip_y0) y0 = g_clip_y0;
    if (x1 > g_clip_x1) x1 = g_clip_x1;
    if (y1 > g_clip_y1) y1 = g_clip_y1;
    if (x1 <= x0 || y1 <= y0) return;
    if (a >= 255) { fill_rect_buf(buf, x0, y0, x1 - x0, y1 - y0, rgb); return; }

    unsigned int sr = (rgb >> 16) & 255;
    unsigned int sg = (rgb >> 8) & 255;
    unsigned int sb = rgb & 255;
    for (int j = y0; j < y1; j++) {
        unsigned int *p = buf + j * g_pitch_px + x0;
        for (int i = x0; i < x1; i++) {
            unsigned int d = *p;
            unsigned int r = (sr * a + ((d >> 16) & 255) * (255 - a)) / 255;
            unsigned int g = (sg * a + ((d >> 8) & 255) * (255 - a)) / 255;
            unsigned int b = (sb * a + (d & 255) * (255 - a)) / 255;
            *p++ = (r << 16) | (g << 8) | b;
        }
    }
}

/* 把窗口客户区内容合成到 back。a 为客户区整体不透明度，
 * 255 时走 memcpy 快路径。 */
static void blit_shm_to_back(struct window *w, int rx0, int ry0, int rx1, int ry1,
                             unsigned int a) {
    int cw = cli_w(w);
    int ch = cli_h(w);
    int cx = cli_x(w);
    int cy = cli_y(w);

    int max_w = cw;
    int max_h = ch;
    if (w->kind == WM_KIND_NORMAL) {
        /* 交互缩放中窗口框可能比应用缓冲大，可视客户区以窗口框为准。 */
        max_w = w->w - 2 * BORDER;
        max_h = w->h - TITLE_H - BORDER;
    } else {
        max_w = w->w;
        max_h = w->h;
    }
    if (max_w <= 0 || max_h <= 0) return;

    int vis_w = cw < max_w ? cw : max_w;
    int vis_h = ch < max_h ? ch : max_h;
    if (vis_w <= 0 || vis_h <= 0) return;

    /* 应用缓冲还没跟上窗口尺寸时，多出来的条带按同一 alpha 铺黑底；
     * 否则半透明窗口会整块透出桌面，看起来像内容没画。 */
    if (max_w > vis_w)
        blend_rect_buf(g_back, cx + vis_w, cy, max_w - vis_w, vis_h, 0, a);
    if (max_h > vis_h)
        blend_rect_buf(g_back, cx, cy + vis_h, max_w, max_h - vis_h, 0, a);

    int x0 = cx;
    int x1 = cx + vis_w;
    int y0 = cy;
    int y1 = cy + vis_h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)g_W) x1 = g_W;
    if (y1 > (int)g_H) y1 = g_H;

    if (x0 < rx0) x0 = rx0;
    if (y0 < ry0) y0 = ry0;
    if (x1 > rx1) x1 = rx1;
    if (y1 > ry1) y1 = ry1;
    if (x1 <= x0 || y1 <= y0) return;

    /* CMD 模式：把应用的绘制命令直接执行到合成缓冲里。
     * 命令坐标是客户区坐标，这里加 (cx, cy) 偏移并受重绘区裁剪。 */
    if (w->cmd_mode && w->cmds) {
        struct draw_target t;
        draw_target_init_legacy(&t, g_back, (int)g_W, (int)g_H, (int)g_pitch_px);
        draw_push_clip(&t, x0, y0, x1, y1);
        draw_cmd_execute(w->cmds, &t, cx, cy);
        return;
    }

    int sx = x0 - cx;
    int sy = y0 - cy;
    int blend = (a < 255);

    for (int y = y0; y < y1; y++) {
        unsigned int *dst = g_back + y * g_pitch_px + x0;
        unsigned int *src = w->pixels + (sy + (y - y0)) * cw + sx;
        if (!blend) {
            memcpy(dst, src, (x1 - x0) * 4);
        } else {
            for (int x = 0; x < x1 - x0; x++) {
                unsigned int c = src[x];
                unsigned int d = dst[x];
                unsigned int r = (((c >> 16) & 255) * a + ((d >> 16) & 255) * (255 - a)) / 255;
                unsigned int g = (((c >> 8) & 255) * a + ((d >> 8) & 255) * (255 - a)) / 255;
                unsigned int b = ((c & 255) * a + (d & 255) * (255 - a)) / 255;
                dst[x] = (r << 16) | (g << 8) | b;
            }
        }
    }
}

static void alpha_blit_rect(unsigned int *src, unsigned int *dst, int stride,
                            int x0, int y0, int x1, int y1, unsigned int a) {
    for (int y = y0; y < y1; y++) {
        unsigned int *s = src + y * stride + x0;
        unsigned int *d = dst + y * stride + x0;
        for (int x = x0; x < x1; x++) {
            unsigned int c = *s++;
            unsigned int bg = *d;
            unsigned int r = (((c >> 16) & 255) * a + ((bg >> 16) & 255) * (255 - a)) / 255;
            unsigned int g = (((c >> 8) & 255) * a + ((bg >> 8) & 255) * (255 - a)) / 255;
            unsigned int b = ((c & 255) * a + (bg & 255) * (255 - a)) / 255;
            *d++ = (r << 16) | (g << 8) | b;
        }
    }
}

static void draw_title_text(struct window *w);

/* ---------- 三按钮 ---------- */

static void draw_ctrl_minimize(int bx, int by, unsigned int bg) {
    fill_rect_buf(g_back, bx, by, CTRL_BTN_SIZE, CTRL_BTN_SIZE, bg);
    for (int i = 0; i < 8; i++)
        put_pixel_buf(g_back, bx + 4 + i, by + 8, 0xD8D8D8);
}

static void draw_ctrl_maximize(int bx, int by, unsigned int bg) {
    fill_rect_buf(g_back, bx, by, CTRL_BTN_SIZE, CTRL_BTN_SIZE, bg);
    for (int i = 0; i < 8; i++) {
        put_pixel_buf(g_back, bx + 4 + i, by + 4, 0xD8D8D8);
        put_pixel_buf(g_back, bx + 4 + i, by + 12, 0xD8D8D8);
        put_pixel_buf(g_back, bx + 4, by + 4 + i, 0xD8D8D8);
        put_pixel_buf(g_back, bx + 12, by + 4 + i, 0xD8D8D8);
    }
}

static void draw_ctrl_close(int bx, int by, unsigned int color) {
    fill_rect_buf(g_back, bx, by, CTRL_BTN_SIZE, CTRL_BTN_SIZE, color);
    for (int i = 0; i < 8; i++) {
        put_pixel_buf(g_back, bx + 4 + i, by + 4 + i, 0xFFFFFF);
        put_pixel_buf(g_back, bx + 12 - i, by + 4 + i, 0xFFFFFF);
    }
}

/* ---------- tab 分组 ---------- */

static int tab_group_of(struct window *w) {
    if (!w || w->kind != WM_KIND_NORMAL) return 0;
    if (strncmp(w->title, "Files", 5) == 0 || strncmp(w->title, "File", 4) == 0) return 1;
    if (strncmp(w->title, "Terminal", 8) == 0) return 2;
    return 0;
}

static int tab_count(int group) {
    int n = 0;
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (g_wins[i].used && tab_group_of(&g_wins[i]) == group) n++;
    return n;
}

static struct window *tab_nth(int group, int n) {
    for (int seq = 1; seq < g_tab_seq; seq++)
        for (int i = 0; i < MAX_WINDOWS; i++) {
            struct window *w = &g_wins[i];
            if (w->used && tab_group_of(w) == group && w->tab_seq == seq) {
                if (n-- == 0) return w;
            }
        }
    return NULL;
}

/* 关闭当前 tab 后，优先接管“下一个”tab；没有下一个再回到第一个。 */
static struct window *tab_after(int group, int seq) {
    struct window *best = NULL;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        struct window *w = &g_wins[i];
        if (!w->used || tab_group_of(w) != group) continue;
        if (w->tab_seq <= seq) continue;
        if (!best || w->tab_seq < best->tab_seq) best = w;
    }
    return best ? best : tab_nth(group, 0);
}

/* 第 n 个 tab 的横向起点；超出 limit 后返回 limit（用于命中测试与绘制一致） */
static int tab_x_at(int start, int idx) {
    return start + idx * (TAB_W + TAB_GAP);
}

/* 计算在 [start, limit) 内能放下的 tab 数 */
static int tab_fit_count(int start, int limit) {
    int n = 0;
    while (tab_x_at(start, n) + TAB_W <= limit) n++;
    return n;
}

/* ---------- 窗口装饰 ---------- */

static void draw_glyph_alpha(int x, int y, int gw, uint32_t fg,
                             const uint8_t *cov, int cov_stride) {
    struct draw_target t;
    draw_target_init_legacy(&t, g_back, (int)g_W, (int)g_H, (int)g_pitch_px);
    t.clip[0][0] = g_clip_x0;
    t.clip[0][1] = g_clip_y0;
    t.clip[0][2] = g_clip_x1;
    t.clip[0][3] = g_clip_y1;
    draw_cell_glyph(&t, x, y, gw, FONT_H, cov, cov_stride, draw_opaque(fg), 255);
}

static void draw_tab_text(int x, int y, int limit, const char *s) {
    const unsigned char *p = (const unsigned char*)s;
    while (*p) {
        uint32_t cp;
        int n = ufont_utf8_decode(p, &cp);
        int gstride = 16, gw = 0, gh = 0;
        const uint8_t *g = wm_font_glyph_cell((int)cp, &gstride, &gw, &gh);
        if (!g) g = wm_font_glyph_cell('?', &gstride, &gw, &gh);
        if (!gw) gw = FONT_W;
        if (x + gw > limit) break;
        if (g) draw_glyph_alpha(x, y, gw, 0xFFFFFF, g, gstride);
        x += gw; p += n;
    }
}

static void draw_tab_bar(struct window *w) {
    if (!wm_font_loaded()) return;
    int group = tab_group_of(w);
    int start = w->x + 4;
    int limit = w->x + w->w - CTRL_BTN_MARGIN - CTRL_BTN_SIZE * 3 - CTRL_BTN_GAP * 2 - 4;
    int ty = w->y + 2;
    int total = tab_count(group);
    int fit = tab_fit_count(start, limit);
    int n = (fit < total) ? fit : total;

    for (int i = 0; i < n; i++) {
        struct window *t = tab_nth(group, i);
        if (!t) break;
        int x = tab_x_at(start, i);
        fill_rect_buf(g_back, x, ty, TAB_W, TITLE_H - 4,
                      t == w ? 0x3A6EA5 : 0x2A3A50);
        char label[40];
        if (group == 2) snprintf(label, sizeof(label), "Term %d", i + 1);
        else snprintf(label, sizeof(label), "%s", t->title);
        draw_tab_text(x + 4, w->y + (TITLE_H - FONT_H) / 2,
                      x + TAB_W - 16, label);
        for (int k = 0; k < 10; k++) {
            put_pixel_buf(g_back, x + TAB_W - 12 + k, w->y + 6 + k, 0xE0E0E0);
            put_pixel_buf(g_back, x + TAB_W - 2 - k, w->y + 6 + k, 0xE0E0E0);
        }
    }

    int px = tab_x_at(start, n);
    if (px + 18 <= limit) {
        fill_rect_buf(g_back, px, ty, 18, TITLE_H - 4, 0x2A3A50);
        fill_rect_buf(g_back, px + 8, w->y + 6, 2, 12, 0xFFFFFF);
        fill_rect_buf(g_back, px + 3, w->y + 11, 12, 2, 0xFFFFFF);
    }
}

/* 只画外框装饰：阴影、标题栏、边框、tab 栏与控制按钮。
 * 不写客户区，这样客户区可以透出桌面（半透明内容），
 * 也可以由调用方另行合成应用像素。 */
static void render_win_decor(struct window *w) {
    if (w->kind != WM_KIND_NORMAL) return;

    unsigned int title_bg = (w == g_focus) ? COL_TITLE : COL_TITLE_INACTIVE;
    /* 阴影只画窗口本体右侧/下方的 4px 条带。以前是往 (x+4,y+4) 铺一整块
     * 黑底再让窗口盖住它，客户区一旦透明，那块黑底就会把桌面挡掉。 */
    fill_rect_buf(g_back, w->x + w->w, w->y, 4, w->h + 4, 0x000000);
    fill_rect_buf(g_back, w->x, w->y + w->h, w->w + 4, 4, 0x000000);
    fill_rect_buf(g_back, w->x, w->y, w->w, TITLE_H, title_bg);
    fill_rect_buf(g_back, w->x, w->y, w->w, 1, 0x3A3A3A);
    fill_rect_buf(g_back, w->x, w->y + TITLE_H - 1, w->w, 1, 0x2A2A2A);
    fill_rect_buf(g_back, w->x, w->y + w->h - BORDER, w->w, BORDER, COL_BORDER);
    fill_rect_buf(g_back, w->x, w->y, BORDER, w->h, COL_BORDER);
    fill_rect_buf(g_back, w->x + w->w - BORDER, w->y, BORDER, w->h, COL_BORDER);

    if (tab_group_of(w)) draw_tab_bar(w);
    else draw_title_text(w);

    int by = w->y + (TITLE_H - CTRL_BTN_SIZE) / 2;
    int bx_close = w->x + w->w - CTRL_BTN_MARGIN - CTRL_BTN_SIZE;
    int bx_max   = bx_close - CTRL_BTN_GAP - CTRL_BTN_SIZE;
    int bx_min   = bx_max   - CTRL_BTN_GAP - CTRL_BTN_SIZE;

    unsigned int close_col = (w == g_focus) ? COL_CLOSE_HL : COL_CLOSE;

    draw_ctrl_minimize(bx_min, by, title_bg);
    draw_ctrl_maximize(bx_max, by, title_bg);
    draw_ctrl_close(bx_close, by, close_col);
}

/* 不透明窗口：装饰 + 客户区黑底一次画完。 */
static void render_win_frame(struct window *w) {
    if (w->kind != WM_KIND_NORMAL) return;

    render_win_decor(w);

    int actual_cw = w->w - 2 * BORDER;
    int actual_ch = w->h - TITLE_H - BORDER;
    fill_rect_buf(g_back, cli_x(w), cli_y(w), actual_cw, actual_ch, 0x000000);
}

static void draw_title_text(struct window *w) {
    if (!wm_font_loaded()) return;

    int tx = w->x + 8;
    int ty = w->y + (TITLE_H - FONT_H) / 2;
    int tx_limit = w->x + w->w - CTRL_BTN_MARGIN - CTRL_BTN_SIZE * 3 - CTRL_BTN_GAP * 2 - 8;

    const unsigned char *p = (const unsigned char*)w->title;
    while (*p) {
        uint32_t cp;
        int n = ufont_utf8_decode(p, &cp);
        int gstride = 16, gw = 0, gh = 0;
        const uint8_t *g = wm_font_glyph_cell((int)cp, &gstride, &gw, &gh);
        if (!g) g = wm_font_glyph_cell('?', &gstride, &gw, &gh);
        if (!gw) gw = FONT_W;
        if (tx + gw > tx_limit) break;
        if (g) {
            draw_glyph_alpha(tx, ty, gw,
                             (w == g_focus) ? COL_TITLE_FG
                                            : COL_TITLE_FG_INACTIVE, g, gstride);
        }
        tx += gw;
        p += n;
    }
}

/* ---------- 分层 ---------- */

static int layer_of(struct window *w) {
    switch (w->kind) {
        case WM_KIND_WALLPAPER: return 0;
        case WM_KIND_NORMAL:    return 1;
        case WM_KIND_DOCK:      return 2;
        case WM_KIND_POPUP:     return 3;
        case WM_KIND_LOGIN:     return 4;
        default: return 1;
    }
}

/* ==================== 会话可见性 ====================
 * 快速用户切换时，非前台会话的窗口不参与合成、命中测试和键盘路由，
 * 但其进程与窗口对象保留，切回时立即恢复。session 0 为系统会话
 * （init/AUTH/WM/登录窗口），始终可见。 */
static uint32_t g_active_session = 0;

static uint32_t query_session(int pid) {
    struct proc_info pi;
    memset(&pi, 0, sizeof(pi));
    if (proc_query((unsigned int)pid, &pi) != OK) return 0;
    return pi.session_id;
}

static int window_visible(struct window *w) {
    if (!w) return 0;
    if (g_active_session == 0) return 1;
    return w->owner_session == 0 || w->owner_session == g_active_session;
}

static void redraw_region(int x0, int y0, int x1, int y1) {
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)g_W) x1 = (int)g_W;
    if (y1 > (int)g_H) y1 = (int)g_H;
    if (x1 <= x0 || y1 <= y0) return;

    set_clip(x0, y0, x1, y1);

    struct window *wall = NULL;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (g_wins[i].used && g_wins[i].kind == WM_KIND_WALLPAPER &&
            window_visible(&g_wins[i])) {
            wall = &g_wins[i];
            break;
        }
    }
    if (wall) {
        int cw = wall->cw;
        for (int y = y0; y < y1; y++) {
            unsigned int *dst = g_back + y * g_pitch_px + x0;
            unsigned int *src = wall->pixels + y * cw + x0;
            memcpy(dst, src, (x1 - x0) * 4);
        }
    } else {
        fill_rect_buf(g_back, x0, y0, x1 - x0, y1 - y0, COL_BG);
    }

    /* 按 (layer, z) 排序后合成。旧实现从 z=0 一路扫到 g_next_z，
     * 而 z 会随焦点切换不断增大，拖动时每帧要空转成千上万次。 */
    struct window *order[MAX_WINDOWS];
    int n = 0;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        struct window *w = &g_wins[i];
        if (!w->used || w->minimized) continue;
        /* 非前台会话的窗口不参与合成（session 0 为系统会话）。 */
        if (g_active_session != 0 && w->owner_session != 0 &&
            w->owner_session != g_active_session) continue;
        if (w == g_dragging) continue;
        if (layer_of(w) == 0) continue;         /* 壁纸已单独绘制 */
        order[n++] = w;
    }
    for (int i = 1; i < n; i++) {
        struct window *key = order[i];
        int j = i - 1;
        while (j >= 0 && (layer_of(order[j]) > layer_of(key) ||
               (layer_of(order[j]) == layer_of(key) &&
                order[j]->z > key->z))) {
            order[j + 1] = order[j];
            j--;
        }
        order[j + 1] = key;
    }

    for (int i = 0; i < n; i++) {
        struct window *w = order[i];
        int layer = layer_of(w);
        if (layer == 1) {
            if (w->x + 4 >= x1 || w->x + w->w + 4 <= x0) continue;
            if (w->y + 4 >= y1 || w->y + w->h + 4 <= y0) continue;

            unsigned int fa = eff_alpha(w->alpha);
            unsigned int ca = eff_alpha(w->content_alpha);

            if (fa < 255 && g_scratch) {
                /* 外框半透明：先把装饰画到桌面快照（g_scratch）上，
                 * 再整体按外框 alpha 混合回合成缓冲。客户区在快照里
                 * 仍是桌面本身，混合时是恒等变换，不会重复压暗，
                 * 客户区透明度交给下面的内容合成单独处理。 */
                unsigned int *real_back = g_back;
                int bx0 = w->x, by0 = w->y;
                int bx1 = w->x + w->w + 4, by1 = w->y + w->h + 4;
                if (bx0 < x0) bx0 = x0;
                if (by0 < y0) by0 = y0;
                if (bx1 > x1) bx1 = x1;
                if (by1 > y1) by1 = y1;
                for (int yy = by0; yy < by1; yy++)
                    memcpy(g_scratch + yy * g_pitch_px + bx0,
                           real_back + yy * g_pitch_px + bx0,
                           (bx1 - bx0) * 4);
                g_back = g_scratch;
                render_win_decor(w);
                g_back = real_back;
                alpha_blit_rect(g_scratch, real_back, g_pitch_px,
                                bx0, by0, bx1, by1, fa);
            } else {
                /* 外框不透明（或没有离屏缓冲）：装饰直接画在背面缓冲上。 */
                render_win_decor(w);
            }
            blit_shm_to_back(w, x0, y0, x1, y1, ca);
            continue;
        }

        if (w->x >= x1 || w->x + w->w <= x0) continue;
        if (w->y >= y1 || w->y + w->h <= y0) continue;

        blit_shm_to_back(w, x0, y0, x1, y1, eff_alpha(w->alpha));
    }

    reset_clip();
    if (!g_no_present) blit_back_to_fb(x0, y0, x1, y1);
}

static void win_bbox(struct window *w, int *x0, int *y0, int *x1, int *y1) {
    if (w->kind == WM_KIND_NORMAL) {
        *x0 = w->x;
        *y0 = w->y;
        *x1 = w->x + w->w + 4;
        *y1 = w->y + w->h + 4;
    } else {
        *x0 = w->x;
        *y0 = w->y;
        *x1 = w->x + w->w;
        *y1 = w->y + w->h;
    }
}

/* ==================== 鼠标 ==================== */

#define CUR_W 12
#define CUR_H 16

static const unsigned short cursor_bits[CUR_H] = {
    0x8000, 0xC000, 0xE000, 0xF000,
    0xF800, 0xFC00, 0xFE00, 0xFF00,
    0xFF80, 0xFFC0, 0xE000, 0xD000,
    0x8800, 0x0000, 0x0000, 0x0000,
};

/* 边框缩放光标：0 箭头 / 1 水平 / 2 垂直 / 3 对角 */
static int g_cursor_shape = 0;

static const unsigned short cursor_bits_h[CUR_H] = {
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x4020, 0xC030, 0xFFF0,
    0xFFF0, 0xC030, 0x4020, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
};
static const unsigned short cursor_bits_v[CUR_H] = {
    0x0000, 0x0000, 0x0600, 0x0F00, 0x1F80, 0x0600, 0x0600, 0x0600,
    0x0600, 0x0600, 0x1F80, 0x0F00, 0x0600, 0x0000, 0x0000, 0x0000,
};
static const unsigned short cursor_bits_d[CUR_H] = {
    0x0000, 0x0000, 0x0060, 0x00E0, 0x01C0, 0x0380, 0x0700, 0x0E00,
    0x1C00, 0x3800, 0x7000, 0x6000, 0x0000, 0x0000, 0x0000, 0x0000,
};

static const unsigned short *cursor_bits_now(void) {
    if (g_cursor_shape == 1) return cursor_bits_h;
    if (g_cursor_shape == 2) return cursor_bits_v;
    if (g_cursor_shape == 3) return cursor_bits_d;
    return cursor_bits;
}

static int mouse_x = 0, mouse_y = 0;
static int mouse_prev_x = -1, mouse_prev_y = -1;
static unsigned int mouse_save[CUR_W * CUR_H];

static int mouse_intersects_rect(int x0, int y0, int x1, int y1) {
    return x1 > mouse_x && x0 < mouse_x + CUR_W &&
           y1 > mouse_y && y0 < mouse_y + CUR_H;
}

/* 软件光标：在 VRAM 前缓冲直接读-改-写。
 * 合成前 mouse_restore 把上次覆盖的像素写回；
 * 合成后 mouse_draw 把光标重新叠上去。 */
static void mouse_restore(void) {
    if (mouse_prev_x < 0) return;
    mark_flush(mouse_prev_x, mouse_prev_y,
               mouse_prev_x + CUR_W, mouse_prev_y + CUR_H);
    for (int j = 0; j < CUR_H; j++) {
        int py = mouse_prev_y + j;
        if (py < 0 || py >= (int)g_H) continue;
        for (int i = 0; i < CUR_W; i++) {
            int px = mouse_prev_x + i;
            if (px < 0 || px >= (int)g_W) continue;
            g_fb[py * g_pitch_px + px] = mouse_save[j * CUR_W + i];
        }
    }
    mouse_prev_x = -1;
    mouse_prev_y = -1;
}

static void mouse_draw(void) {
    mark_flush(mouse_x, mouse_y, mouse_x + CUR_W, mouse_y + CUR_H);
    const unsigned short *bits = cursor_bits_now();
    for (int j = 0; j < CUR_H; j++) {
        unsigned short row = bits[j];
        int py = mouse_y + j;
        if (py < 0 || py >= (int)g_H) continue;
        for (int i = 0; i < CUR_W; i++) {
            int px = mouse_x + i;
            if (px < 0 || px >= (int)g_W) continue;
            int off = py * g_pitch_px + px;
            mouse_save[j * CUR_W + i] = g_fb[off];
            if (row & (0x8000 >> i)) g_fb[off] = 0xFFFFFF;
        }
    }
    mouse_prev_x = mouse_x;
    mouse_prev_y = mouse_y;
}

/* ==================== 边框缩放 ==================== */

static int resize_edge_at(struct window *w, int mx, int my) {
    if (!w || w->kind != WM_KIND_NORMAL || w->maximized || w->minimized)
        return 0;
    if (mx < w->x || mx >= w->x + w->w || my < w->y || my >= w->y + w->h)
        return 0;

    int e = 0;
    if (mx < w->x + RESIZE_GRIP) e |= RZ_LEFT;
    else if (mx >= w->x + w->w - RESIZE_GRIP) e |= RZ_RIGHT;
    if (my < w->y + RESIZE_GRIP) e |= RZ_TOP;
    else if (my >= w->y + w->h - RESIZE_GRIP) e |= RZ_BOTTOM;
    return e;
}

static int resize_cursor_for(int edge) {
    int h = (edge & (RZ_LEFT | RZ_RIGHT)) != 0;
    int v = (edge & (RZ_TOP | RZ_BOTTOM)) != 0;
    if (h && v) return 3;
    if (h) return 1;
    if (v) return 2;
    return 0;
}

/* 拖动边框时实时改变外框尺寸；客户区尺寸在松开鼠标后通过
 * WM_EV_RESIZE 通知应用重新分配，避免拖动过程中反复重建 shm。 */
static void apply_resize(int mx, int my) {
    struct window *w = g_resizing;
    if (!w || !w->used) { g_resizing = NULL; return; }

    int dx = mx - g_rz_mx;
    int dy = my - g_rz_my;
    int nx = g_rz_x, ny = g_rz_y, nw = g_rz_w, nh = g_rz_h;

    if (g_rz_edge & RZ_LEFT)   { nx = g_rz_x + dx; nw = g_rz_w - dx; }
    if (g_rz_edge & RZ_RIGHT)  nw = g_rz_w + dx;
    if (g_rz_edge & RZ_TOP)    { ny = g_rz_y + dy; nh = g_rz_h - dy; }
    if (g_rz_edge & RZ_BOTTOM) nh = g_rz_h + dy;

    int min_cw = w->min_w ? (int)w->min_w : 160;
    int min_ch = w->min_h ? (int)w->min_h : 90;
    int min_ow = min_cw + 2 * BORDER;
    int min_oh = min_ch + TITLE_H + BORDER;
    if (nw < min_ow) {
        if (g_rz_edge & RZ_LEFT) nx = g_rz_x + g_rz_w - min_ow;
        nw = min_ow;
    }
    if (nh < min_oh) {
        if (g_rz_edge & RZ_TOP) ny = g_rz_y + g_rz_h - min_oh;
        nh = min_oh;
    }
    if (w->max_w && nw > (int)w->max_w + 2 * BORDER) {
        nw = (int)w->max_w + 2 * BORDER;
        if (g_rz_edge & RZ_LEFT) nx = g_rz_x + g_rz_w - nw;
    }
    if (w->max_h && nh > (int)w->max_h + TITLE_H + BORDER) {
        nh = (int)w->max_h + TITLE_H + BORDER;
        if (g_rz_edge & RZ_TOP) ny = g_rz_y + g_rz_h - nh;
    }

    if (nx == w->x && ny == w->y && nw == w->w && nh == w->h) {
        /* 到达最小/最大尺寸时窗口不再变化，但光标仍要跟随。 */
        if (mx != mouse_x || my != mouse_y) {
            mouse_restore();
            mouse_x = mx;
            mouse_y = my;
            mouse_draw();
        }
        return;
    }

    int ox0, oy0, ox1, oy1;
    win_bbox(w, &ox0, &oy0, &ox1, &oy1);
    w->x = nx; w->y = ny; w->w = nw; w->h = nh;
    int nx0, ny0, nx1, ny1;
    win_bbox(w, &nx0, &ny0, &nx1, &ny1);

    int ux0 = ox0 < nx0 ? ox0 : nx0;
    int uy0 = oy0 < ny0 ? oy0 : ny0;
    int ux1 = ox1 > nx1 ? ox1 : nx1;
    int uy1 = oy1 > ny1 ? oy1 : ny1;

    mouse_restore();
    g_no_present = 1;
    redraw_region(ux0, uy0, ux1, uy1);
    g_no_present = 0;
    blit_back_to_fb(ux0, uy0, ux1, uy1);
    mouse_x = mx;
    mouse_y = my;
    mouse_draw();
}

static void finish_resize(void) {
    struct window *w = g_resizing;
    g_resizing = NULL;
    if (!w || !w->used) return;

    int cw = w->w - 2 * BORDER;
    int ch = w->h - TITLE_H - BORDER;
    if (cw != w->cw || ch != w->ch)
        request_client_resize(w, cw, ch);
}

/* ---------- 拖动图层缓存 ---------- */

/* 烘焙：外框装饰画进图层（RGB），alpha 由几何决定——客户区用内容 alpha，
 * 其余用外框 alpha，最后整体预乘。位置/尺寸/alpha 任一变化都视为失效。 */
static int drag_cache_prepare(struct window *w) {
    if (!g_drag_layer) return 0;
    if (g_dc_valid && g_dc_win == w &&
        g_dc_w == w->w && g_dc_h == w->h &&
        g_dc_cw == w->cw && g_dc_ch == w->ch &&
        g_dc_alpha == w->alpha && g_dc_calpha == w->content_alpha)
        return 1;
    if (!w->pixels || w->w <= 0 || w->h <= 0) return 0;

    /* 窗口有部分在屏幕外时图层会被裁掉，拖回来会缺一块；
     * 这种情况不缓存，交给完整重绘。 */
    if (w->x < 0 || w->y < 0 ||
        w->x + w->w + 4 > (int)g_W || w->y + w->h + 4 > (int)g_H)
        return 0;

    unsigned int fa = eff_alpha(w->alpha);
    unsigned int ca = eff_alpha(w->content_alpha);

    int lx0 = w->x, ly0 = w->y;
    int lx1 = w->x + w->w + 4, ly1 = w->y + w->h + 4;

    for (int y = ly0; y < ly1; y++)
        memset(g_drag_layer + y * g_pitch_px + lx0, 0, (size_t)(lx1 - lx0) * 4);

    unsigned int *real_back = g_back;
    int sx0 = g_clip_x0, sy0 = g_clip_y0, sx1 = g_clip_x1, sy1 = g_clip_y1;
    g_back = g_drag_layer;
    set_clip(lx0, ly0, lx1, ly1);
    render_win_decor(w);
    g_back = real_back;
    set_clip(sx0, sy0, sx1, sy1);

    int clx = cli_x(w), cly = cli_y(w);
    int max_w = w->w - 2 * BORDER, max_h = w->h - TITLE_H - BORDER;
    if (max_w < 0) max_w = 0;
    if (max_h < 0) max_h = 0;
    int vis_w = w->cw < max_w ? w->cw : max_w;
    int vis_h = w->ch < max_h ? w->ch : max_h;

    for (int y = ly0; y < ly1; y++) {
        unsigned int *row = g_drag_layer + y * g_pitch_px;
        int in_client = (y >= cly && y < cly + max_h);
        const unsigned int *src = NULL;
        if (y >= cly && y < cly + vis_h)
            src = w->pixels + (size_t)(y - cly) * w->cw;
        for (int x = lx0; x < lx1; x++) {
            unsigned int c, a;
            if (in_client && x >= clx && x < clx + max_w) {
                a = ca;
                c = (src && x < clx + vis_w) ? src[x - clx] : 0;
            } else {
                a = fa;
                c = row[x] & 0x00FFFFFFu;
            }
            unsigned int r = (((c >> 16) & 255) * a) / 255;
            unsigned int g = (((c >> 8) & 255) * a) / 255;
            unsigned int b = ((c & 255) * a) / 255;
            row[x] = (a << 24) | (r << 16) | (g << 8) | b;
        }
    }

    g_dc_valid  = 1;
    g_dc_win    = w;
    g_dc_ox     = w->x;  g_dc_oy = w->y;
    g_dc_x0     = lx0;   g_dc_y0 = ly0;
    g_dc_x1     = lx1;   g_dc_y1 = ly1;
    g_dc_w      = w->w;  g_dc_h  = w->h;
    g_dc_cw     = w->cw; g_dc_ch = w->ch;
    g_dc_alpha  = w->alpha;
    g_dc_calpha = w->content_alpha;
    return 1;
}

/* 把缓存的预乘图层按 src-over 混合到 (dx,dy)，裁剪到给定矩形与屏幕。 */
static void drag_cache_blit(int dx, int dy, int rx0, int ry0, int rx1, int ry1) {
    int tx0 = dx, ty0 = dy;
    int tx1 = dx + (g_dc_x1 - g_dc_x0);
    int ty1 = dy + (g_dc_y1 - g_dc_y0);
    if (tx0 < rx0) tx0 = rx0;
    if (ty0 < ry0) ty0 = ry0;
    if (tx1 > rx1) tx1 = rx1;
    if (ty1 > ry1) ty1 = ry1;
    if (tx0 < 0) tx0 = 0;
    if (ty0 < 0) ty0 = 0;
    if (tx1 > (int)g_W) tx1 = g_W;
    if (ty1 > (int)g_H) ty1 = g_H;
    if (tx1 <= tx0 || ty1 <= ty0) return;

    int sx = g_dc_x0 + (tx0 - dx);
    int sy = g_dc_y0 + (ty0 - dy);

    for (int y = ty0; y < ty1; y++, sy++) {
        unsigned int *s = g_drag_layer + sy * g_pitch_px + sx;
        unsigned int *d = g_back + y * g_pitch_px + tx0;
        for (int x = tx0; x < tx1; x++, s++, d++) {
            unsigned int sc = *s;
            unsigned int a = sc >> 24;
            if (!a) continue;
            if (a >= 255) { *d = sc & 0x00FFFFFFu; continue; }
            unsigned int bg = *d;
            unsigned int r = ((sc >> 16) & 255) + (((bg >> 16) & 255) * (255 - a)) / 255;
            unsigned int g = ((sc >> 8) & 255) + (((bg >> 8) & 255) * (255 - a)) / 255;
            unsigned int b = (sc & 255) + ((bg & 255) * (255 - a)) / 255;
            *d = (r << 16) | (g << 8) | b;
        }
    }
}

/* 拖动窗口：把已经合成好的像素整体搬走，只重绘让出来的 L 形条带，
 * 不再每次重画壁纸、边框和整个客户区。 */
static void drag_window_move(struct window *w, int nx, int ny, int mx, int my) {
    mouse_restore();

    int ox0, oy0, ox1, oy1;
    win_bbox(w, &ox0, &oy0, &ox1, &oy1);

    /* 半透明窗口不能走"整块像素搬移"：合成缓冲里那一片已经和旧桌面
     * 混在一起，搬到新位置会把旧背景一起带过去（残影），而且透明
     * 窗口该随下方画面实时重算。这里直接对旧/新包围盒重新合成。 */
    if (eff_alpha(w->alpha) < 255 || eff_alpha(w->content_alpha) < 255) {
        int cached = drag_cache_prepare(w);
        w->x = nx;
        w->y = ny;
        int nx0, ny0, nx1, ny1;
        win_bbox(w, &nx0, &ny0, &nx1, &ny1);
        int ux0 = ox0 < nx0 ? ox0 : nx0;
        int uy0 = oy0 < ny0 ? oy0 : ny0;
        int ux1 = ox1 > nx1 ? ox1 : nx1;
        int uy1 = oy1 > ny1 ? oy1 : ny1;

        g_no_present = 1;
        if (cached) {
            /* 快速路径：擦掉旧位置（跳过窗口自身），再把预乘图层在
             * 新位置做一次混合。 */
            g_dragging = w;
            redraw_region(ox0, oy0, ox1, oy1);
            g_dragging = NULL;
            drag_cache_blit(g_dc_x0 + (nx - g_dc_ox),
                            g_dc_y0 + (ny - g_dc_oy),
                            nx0, ny0, nx1, ny1);
            /* 覆盖在窗口之上的 dock/菜单需要重新压回去。这些窗口没有
             * 边框装饰，直接按自身 alpha 重新贴一次内容即可。 */
            for (int i = 0; i < MAX_WINDOWS; i++) {
                struct window *o = &g_wins[i];
                if (!o->used || o == w || o->minimized) continue;
                if (!window_visible(o) || layer_of(o) <= 1) continue;
                if (o->x >= nx1 || o->x + o->w <= nx0) continue;
                if (o->y >= ny1 || o->y + o->h <= ny0) continue;
                blit_shm_to_back(o, nx0, ny0, nx1, ny1, eff_alpha(o->alpha));
            }
        } else {
            /* 回退路径：旧位置（露出下层内容）+ 新位置（重新合成）。 */
            redraw_region(ox0, oy0, ox1, oy1);
            redraw_region(nx0, ny0, nx1, ny1);
        }
        g_no_present = 0;
        blit_back_to_fb(ux0, uy0, ux1, uy1);
        mouse_x = mx;
        mouse_y = my;
        mouse_draw();
        return;
    }

    int dx = nx - w->x;
    int dy = ny - w->y;

    move_rect_back(ox0, oy0, w->w + 4, w->h + 4, dx, dy);
    w->x = nx;
    w->y = ny;

    int nx0, ny0, nx1, ny1;
    win_bbox(w, &nx0, &ny0, &nx1, &ny1);
    int ux0 = ox0 < nx0 ? ox0 : nx0;
    int uy0 = oy0 < ny0 ? oy0 : ny0;
    int ux1 = ox1 > nx1 ? ox1 : nx1;
    int uy1 = oy1 > ny1 ? oy1 : ny1;

    g_dragging = w;
    g_no_present = 1;
    if (ny0 > oy0)      redraw_region(ox0, oy0, ox1, ny0);
    else if (ny1 < oy1) redraw_region(ox0, ny1, ox1, oy1);
    int cy0 = oy0 > ny0 ? oy0 : ny0;
    int cy1 = oy1 < ny1 ? oy1 : ny1;
    if (cy1 > cy0) {
        if (nx0 > ox0)      redraw_region(ox0, cy0, nx0, cy1);
        else if (nx1 < ox1) redraw_region(nx1, cy0, ox1, cy1);
    }

    /* 窗口原先/现在有部分在屏幕外时，像素搬移会带上不可见的陈旧内容，
     * 这里整窗重绘一次保证内容正确（仅这种情况付出重绘代价）。 */
    int offscreen = (ox0 < 0 || oy0 < 0 ||
                     ox1 > (int)g_W || oy1 > (int)g_H ||
                     nx0 < 0 || ny0 < 0 ||
                     nx1 > (int)g_W || ny1 > (int)g_H);
    if (offscreen) {
        render_win_frame(w);
        blit_shm_to_back(w, nx0, ny0, nx1, ny1,
                         eff_alpha(w->content_alpha));
    }

    /* 窗口可能被拖到任务栏/弹出菜单下面：这些高层窗口需要重新压在上面。 */
    for (int i = 0; i < MAX_WINDOWS; i++) {
        struct window *o = &g_wins[i];
        if (!o->used || o == w || o->minimized) continue;
        if (!window_visible(o) || layer_of(o) <= 1) continue;
        int ix0 = nx0 > o->x ? nx0 : o->x;
        int iy0 = ny0 > o->y ? ny0 : o->y;
        int ix1 = nx1 < o->x + o->w ? nx1 : o->x + o->w;
        int iy1 = ny1 < o->y + o->h ? ny1 : o->y + o->h;
        if (ix1 > ix0 && iy1 > iy0)
            redraw_region(ix0, iy0, ix1, iy1);
    }
    g_dragging = NULL;
    g_no_present = 0;

    blit_back_to_fb(ux0, uy0, ux1, uy1);
    mouse_x = mx;
    mouse_y = my;
    mouse_draw();
}

static struct window *find_by_shm(const char *shm_name) {
    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (g_wins[i].used && strcmp(g_wins[i].shm_name, shm_name) == 0)
            return &g_wins[i];
    }
    return NULL;
}

static struct window *find_by_kind(int kind) {
    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (g_wins[i].used && g_wins[i].kind == kind) return &g_wins[i];
    }
    return NULL;
}

/* 查找当前前台会话可见的窗口（壁纸 / dock 等每个桌面各有一份）。 */
static struct window *find_by_kind_active(int kind) {
    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (g_wins[i].used && g_wins[i].kind == kind &&
            window_visible(&g_wins[i]))
            return &g_wins[i];
    }
    return NULL;
}

static int dock_height(void) {
    struct window *dock = find_by_kind_active(WM_KIND_DOCK);
    return dock ? dock->h : 0;
}

/* ==================== WM 状态快照 ==================== */

static void wm_state_save(void) {
    struct wm_state *s = g_wm_state;
    if (!s || s->magic != WM_STATE_MAGIC ||
        s->version != WM_STATE_VERSION) return;

    uint32_t count = 0;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        struct window *w = &g_wins[i];
        if (!w->used || w->kind == WM_KIND_POPUP) continue;
        struct wm_state_entry *e = &s->entries[count++];
        memset(e, 0, sizeof(*e));
        e->used      = 1;
        e->id        = w->id;
        e->kind      = (uint32_t)w->kind;
        e->x         = w->x; e->y = w->y;
        e->w         = w->w; e->h = w->h;
        e->cw        = w->cw; e->ch = w->ch;
        e->owner_pid = (uint32_t)w->owner_pid;
        e->minimized = (uint32_t)w->minimized;
        e->maximized = (uint32_t)w->maximized;
        e->z         = (uint32_t)w->z;
        e->cursor    = w->cursor;
        e->alpha     = w->alpha;
        e->content_alpha = w->content_alpha;
        e->cmd_mode  = (uint32_t)w->cmd_mode;
        e->tab_seq   = w->tab_seq;
        strncpy(e->shm_name, w->shm_name, sizeof(e->shm_name) - 1);
        strncpy(e->ev_name, w->ev_name, sizeof(e->ev_name) - 1);
        strncpy(e->title, w->title, sizeof(e->title) - 1);
    }
    s->count = count;
}

static void wm_state_restore(void) {
    struct wm_state *s = g_wm_state;
    if (!s || s->magic != WM_STATE_MAGIC ||
        s->version != WM_STATE_VERSION) return;

    int max_z = 0;
    uint32_t max_id = 0;
    int max_seq = 0;

    for (uint32_t i = 0; i < s->count && i < MAX_WINDOWS; i++) {
        struct wm_state_entry *e = &s->entries[i];
        if (!e->used || e->kind == WM_KIND_POPUP) continue;
        if (e->owner_pid == 0 || e->shm_name[0] == '\0' ||
            e->ev_name[0] == '\0' || e->cw <= 0 || e->ch <= 0) continue;

        /* 客户端已经退出就不要恢复窗口。 */
        struct proc_info pi;
        if (proc_query(e->owner_pid, &pi) != OK) continue;

        int slot = -1;
        for (int j = 0; j < MAX_WINDOWS; j++)
            if (!g_wins[j].used) { slot = j; break; }
        if (slot < 0) break;

        int shm_size = e->cmd_mode ? shm_total_size_cmd(e->cw, e->ch)
                                   : shm_total_size(e->cw, e->ch);
        int shm_id = sys_shm_open(e->shm_name, shm_size, 0);
        if (shm_id < 0) continue;
        unsigned int addr = sys_mmap(0, shm_size,
                                 PROT_READ | PROT_WRITE,
                                 MAP_SHARED, shm_id, 0);
        if ((int)addr <= 0) continue;

        int ev_w = pipe_open(e->ev_name, 1);
        if (ev_w < 0) {
            sys_munmap(addr, shm_size);
            continue;
        }

        struct window *w = &g_wins[slot];
        memset(w, 0, sizeof(*w));
        w->id        = e->id;
        w->used      = 1;
        w->kind      = (int)e->kind;
        w->x         = e->x; w->y = e->y;
        w->cw        = e->cw; w->ch = e->ch;
        if (e->kind == WM_KIND_NORMAL) {
            w->w = w->cw + 2 * BORDER;
            w->h = w->ch + TITLE_H + BORDER;
        } else {
            w->w = e->w; w->h = e->h;
        }
        w->owner_pid = (int)e->owner_pid;
        w->owner_session = pi.session_id;
        w->minimized = (int)e->minimized;
        w->maximized = (int)e->maximized;
        w->z         = (int)e->z;
        w->cursor    = e->cursor;
        w->alpha     = e->alpha;
        w->content_alpha = e->content_alpha;
        w->cmd_mode  = (int)e->cmd_mode;
        w->tab_seq   = e->tab_seq;
        strncpy(w->shm_name, e->shm_name, sizeof(w->shm_name) - 1);
        strncpy(w->ev_name, e->ev_name, sizeof(w->ev_name) - 1);
        strncpy(w->title, e->title, sizeof(w->title) - 1);
        w->event_w = ev_w;
        w->shm_idx = shm_id;
        w->map_addr = addr;
        w->map_size = shm_size;
        w->shm = (struct shm_hdr*)addr;
        w->counter = &w->shm->counter;
        w->pixels = (unsigned int*)(addr + SHM_HDR_SIZE);
        if (w->cmd_mode)
            w->cmds = (struct draw_cmd_list*)shm_cmd_area((void*)addr,
                                                          e->cw, e->ch);
        w->last_seen = 0;

        if (w->z > max_z) max_z = w->z;
        if (w->id > max_id) max_id = w->id;
        if (w->tab_seq > max_seq) max_seq = w->tab_seq;
    }

    g_next_z = max_z + 1;
    g_next_win_id = max_id + 1;
    if (g_next_win_id == 0) g_next_win_id = 1;
    g_tab_seq = max_seq + 1;

    g_focus = NULL;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        struct window *w = &g_wins[i];
        if (!w->used || !window_can_focus(w) || w->minimized) continue;
        if (!g_focus || w->z > g_focus->z) g_focus = w;
    }
}

static void wm_state_init(void) {
    int shm_id = sys_shm_open(WM_STATE_NAME, sizeof(struct wm_state), 0);
    if (shm_id < 0) return;
    unsigned int addr = sys_mmap(0, sizeof(struct wm_state),
                             PROT_READ | PROT_WRITE,
                             MAP_SHARED, shm_id, 0);
    if ((int)addr <= 0) return;

    g_wm_state = (struct wm_state*)addr;
    if (g_wm_state->magic != WM_STATE_MAGIC ||
        g_wm_state->version != WM_STATE_VERSION) {
        memset(g_wm_state, 0, sizeof(struct wm_state));
        g_wm_state->magic = WM_STATE_MAGIC;
        g_wm_state->version = WM_STATE_VERSION;
    } else {
        wm_state_restore();
    }
}

/* ==================== 窗口列表推送 ==================== */

static void push_window_list(void) {
    struct window *dock = find_by_kind_active(WM_KIND_DOCK);
    if (!dock || dock->event_w < 0) return;

    /* 按 tab_seq（创建顺序）排序，而不是 g_wins 槽位顺序。
     * 槽位会复用，直接按 slot 遍历会让任务栏出现
     * tab2 / tab1 / tab3 这种和标题栏不一致的顺序。 */
    struct window *ordered[MAX_WINDOWS];
    int n = 0;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (!g_wins[i].used || g_wins[i].kind != WM_KIND_NORMAL) continue;
        struct window *w = &g_wins[i];
        /* 任务栏只列出前台会话的窗口。 */
        if (!window_visible(w)) continue;
        int pos = n;
        while (pos > 0 && ordered[pos - 1]->tab_seq > w->tab_seq) {
            ordered[pos] = ordered[pos - 1];
            pos--;
        }
        ordered[pos] = w;
        n++;
    }
    if (n > MAX_WINDOWS) n = MAX_WINDOWS;

    wm_state_save();

    uint8_t buf[sizeof(struct wm_event) + MAX_WINDOWS * sizeof(struct wm_window_entry)];
    struct wm_event *ev = (struct wm_event*)buf;
    ev->type  = WM_EV_WINDOW_LIST;
    ev->code  = (uint32_t)n;
    ev->x = 0;
    ev->y = 0;
    ev->extra = 0;

    int off = sizeof(struct wm_event);
    for (int i = 0; i < n; i++) {
        struct window *w = ordered[i];
        struct wm_window_entry *e = (struct wm_window_entry*)(buf + off);
        e->id = w->id;
        e->minimized = (uint32_t)w->minimized;
        memset(e->title, 0, 32);
        strncpy(e->title, w->title, 31);
        memset(e->image, 0, sizeof(e->image));
        struct proc_info pi;
        memset(&pi, 0, sizeof(pi));
        if (proc_query((unsigned int)w->owner_pid, &pi) == OK)
            strncpy(e->image, pi.image, sizeof(e->image) - 1);
        off += sizeof(struct wm_window_entry);
    }

    /* dock 不读时不要阻塞 WM；下一次窗口变化会重新推送完整列表。 */
    if (pipe_avail(dock->event_w) + off > WM_EVENT_PIPE_CAP) return;
    pipe_write(dock->event_w, buf, off);
}

/* ==================== 窗口创建/销毁 ==================== */

/* 按目标 maximized 值设置窗口显示状态。
 * 不碰 minimized / z / focus，只调整几何和 maximized 标志；
 * 需要改客户区尺寸时给应用发 WM_EV_RESIZE。 */
static void apply_maximized_state(struct window *w, int want_max) {
    if (!w || w->kind != WM_KIND_NORMAL) return;

    if (want_max) {
        if (!w->maximized) {
            int full_w = (int)g_W - 2 * BORDER;
            int full_h = (int)g_H - dock_height() - TITLE_H - BORDER;
            int need_resize = 1;

            /* 尺寸已接近全屏（新 tab 从全屏 tab 派生），用合理
             * 窗口化尺寸做 restore，否则"还原"后还是全屏。 */
            if (w->cw >= full_w - 8 && w->ch >= full_h - 8) {
                w->restore_x = 120;
                w->restore_y = 80;
                w->restore_w = 600 + 2 * BORDER;
                w->restore_h = 400 + TITLE_H + BORDER;
                need_resize = 0;
            } else {
                w->restore_x = w->x;
                w->restore_y = w->y;
                w->restore_w = w->w;
                w->restore_h = w->h;
            }
            w->maximized = 1;
            w->x = 0;
            w->y = 0;
            w->w = g_W;
            w->h = g_H - dock_height();

            if (need_resize) {
                int new_cw = w->w - 2 * BORDER;
                int new_ch = w->h - TITLE_H - BORDER;
                request_client_resize(w, new_cw, new_ch);
            }
        } else {
            /* 已最大化：位置/尺寸对齐即可 */
            w->x = 0;
            w->y = 0;
            w->w = g_W;
            w->h = g_H - dock_height();
        }
    } else {
        if (w->maximized) {
            w->x = w->restore_x;
            w->y = w->restore_y;
            w->w = w->restore_w;
            w->h = w->restore_h;
            w->maximized = 0;
            int new_cw = w->w - 2 * BORDER;
            int new_ch = w->h - TITLE_H - BORDER;
            request_client_resize(w, new_cw, new_ch);
        }
    }
}

static void activate_tab(struct window *w) {
    int g = tab_group_of(w);
    if (!g) { set_focus(w); return; }

    struct window *old = g_focus;
    int same_group = (old && tab_group_of(old) == g);

    /* 目标显示状态：同组时继承 old 的 maximized；
     * 否则用它自己之前的状态。 */
    int want_max = same_group ? old->maximized : w->maximized;

    for (int i = 0; i < MAX_WINDOWS; i++) {
        struct window *o = &g_wins[i];
        if (!o->used || tab_group_of(o) != g) continue;
        if (o == w) {
            o->minimized = 0;
            o->z = g_next_z++;
        } else {
            o->minimized = 1;
        }
    }

    apply_maximized_state(w, want_max);

    /* 窗口化时 tab 组共享位置；最大化时位置由 helper 接管（0,0）。 */
    if (!want_max && same_group) {
        w->x = old->x;
        w->y = old->y;
    }

    set_focus(w);
    mouse_restore();
    redraw_region(0, 0, g_W, g_H);
    mouse_draw();
    push_window_list();
}

static int tab_hit_test(struct window *w, int mx, int my,
                        struct window **out, int *close_hit, int *plus_hit) {
    if (!w || !tab_group_of(w)) return 0;
    if (my < w->y || my >= w->y + TITLE_H) return 0;
    int group = tab_group_of(w);
    int start = w->x + 4;
    int limit = w->x + w->w - CTRL_BTN_MARGIN - CTRL_BTN_SIZE * 3 - CTRL_BTN_GAP * 2 - 4;
    int total = tab_count(group);
    int fit = tab_fit_count(start, limit);
    int n = (fit < total) ? fit : total;

    for (int i = 0; i < n; i++) {
        int x = tab_x_at(start, i);
        if (mx >= x && mx < x + TAB_W) {
            *out = tab_nth(group, i);
            *close_hit = mx >= x + TAB_W - 14;
            *plus_hit = 0;
            return *out != NULL;
        }
    }
    int px = tab_x_at(start, n);
    if (px + 18 <= limit && mx >= px && mx < px + 18) {
        *out = w; *close_hit = 0; *plus_hit = 1;
        return 1;
    }
    return 0;
}

static struct window *make_app_window(struct wm_request *req) {
    if (req->w == 0 || req->h == 0) return NULL;
    if (req->kind == WM_KIND_LOGIN) {
        if (req->w != g_W || req->h != g_H) return NULL;
    } else if (req->w > 2048 || req->h > 1536) {
        return NULL;
    }
    if (req->kind > WM_KIND_LOGIN) return NULL;

    int slot = -1;
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (!g_wins[i].used) { slot = i; break; }
    if (slot < 0) return NULL;

    struct window *w = &g_wins[slot];
    memset(w, 0, sizeof(*w));
    w->id = g_next_win_id++;
    if (g_next_win_id == 0) g_next_win_id = 1;
    w->used = 1;
    w->kind = req->kind;
    w->cw = req->w;
    w->ch = req->h;
    w->owner_pid = req->owner_pid;
    w->owner_session = query_session((int)req->owner_pid);
    w->minimized = 0;
    w->maximized = 0;
    w->closing = 0;
    w->cursor = WM_CURSOR_ARROW;
    w->min_w = req->min_w;
    w->min_h = req->min_h;
    w->max_w = req->max_w;
    w->max_h = req->max_h;
    w->alpha = 255;
    w->content_alpha = 255;
    w->cmd_mode = (req->flags & WM_FLAG_CMD) ? 1 : 0;
    strncpy(w->title, req->title, sizeof(w->title) - 1);
    strncpy(w->shm_name, req->shm_name, sizeof(w->shm_name) - 1);
    strncpy(w->ev_name, req->ev_name, sizeof(w->ev_name) - 1);
    w->tab_seq = g_tab_seq++;

    if (req->kind == WM_KIND_NORMAL) {
        w->w = req->w + 2 * BORDER;
        w->h = req->h + TITLE_H + BORDER;
        w->x = req->x ? (int)req->x : 120 + slot * 40;
        w->y = req->y ? (int)req->y : 120 + slot * 40;
    } else if (req->kind == WM_KIND_DOCK) {
        w->w = req->w;
        w->h = req->h;
        w->x = (int)req->x;
        w->y = req->y ? (int)req->y : (int)g_H - (int)req->h;
    } else if (req->kind == WM_KIND_POPUP) {
        w->w = req->w;
        w->h = req->h;
        w->x = (int)req->x;
        w->y = (int)req->y;
    } else {
        w->w = req->w;
        w->h = req->h;
        w->x = 0;
        w->y = 0;
    }
    w->z = g_next_z++;

    int shm_size = w->cmd_mode ? shm_total_size_cmd(req->w, req->h)
                               : shm_total_size(req->w, req->h);
    int shm_id = sys_shm_open(req->shm_name, shm_size, 0);
    if (shm_id < 0) { w->used = 0; return NULL; }

    unsigned int addr = sys_mmap(0, shm_size,
                             PROT_READ | PROT_WRITE,
                             MAP_SHARED, shm_id, 0);
    if ((int)addr <= 0) { w->used = 0; return NULL; }

    w->shm_idx = shm_id;
    w->shm = (struct shm_hdr*)addr;
    w->map_addr = addr;
    w->map_size = shm_size;
    w->counter = &w->shm->counter;
    w->pixels = (unsigned int*)(addr + SHM_HDR_SIZE);
    if (w->cmd_mode)
        w->cmds = (struct draw_cmd_list*)shm_cmd_area((void*)addr,
                                                      req->w, req->h);
    w->last_seen = (*w->counter == 0) ? 0 : *w->counter - 1;

    int ev_w = pipe_open(req->ev_name, 1);
    if (ev_w < 0) { w->used = 0; return NULL; }
    w->event_w = ev_w;

    /* tab 组窗口：交给 activate_tab 处理（最小化同组旧 tab、
     * 继承位置、全屏重绘、推送窗口列表）。否则只画自己。 */
    if (w->kind == WM_KIND_NORMAL && tab_group_of(w)) {
        activate_tab(w);
        return w;
    }

    /* 先定焦点再画，否则新窗口首次以"非激活"标题栏配色出现。 */
    if (window_can_focus(w)) set_focus(w);
    mouse_restore();
    if (w->kind == WM_KIND_NORMAL) {
        int bx0, by0, bx1, by1;
        win_bbox(w, &bx0, &by0, &bx1, &by1);
        /* 走完整合成：新窗口可能是半透明的，直接画装饰会盖住桌面。 */
        redraw_region(bx0, by0, bx1, by1);
    }
    mouse_draw();
    push_window_list();
    return w;
}

static void forget_window_buttons(struct window *w) {
    for (int bi = 0; bi < 3; bi++) {
        if (g_mouse_down_win[bi] == w) g_mouse_down_win[bi] = NULL;
    }
}

static void minimize_window(struct window *w) {
    if (!w || w->minimized) return;
    int x0, y0, x1, y1;
    win_bbox(w, &x0, &y0, &x1, &y1);
    w->minimized = 1;
    if (g_focus == w) set_focus(NULL);
    if (g_mouse_entered == w) g_mouse_entered = NULL;
    forget_window_buttons(w);
    mouse_restore();
    redraw_region(x0, y0, x1, y1);
    mouse_draw();
    push_window_list();
}

static void restore_window(struct window *w) {
    if (!w || !w->minimized) return;
    w->minimized = 0;
    w->z = g_next_z++;
    shm_clear_pub(w);
    set_focus(w);
    mouse_restore();
    int x0, y0, x1, y1;
    win_bbox(w, &x0, &y0, &x1, &y1);
    redraw_region(x0, y0, x1, y1);
    mouse_draw();
    push_window_list();
}

static void maximize_window(struct window *w) {
    if (!w || w->kind != WM_KIND_NORMAL || w->maximized) return;

    int ox0, oy0, ox1, oy1;
    win_bbox(w, &ox0, &oy0, &ox1, &oy1);

    w->restore_x = w->x;
    w->restore_y = w->y;
    w->restore_w = w->w;
    w->restore_h = w->h;

    w->x = 0;
    w->y = 0;
    w->w = g_W;
    w->h = g_H - dock_height();
    w->maximized = 1;

    int new_cw = w->w - 2 * BORDER;
    int new_ch = w->h - TITLE_H - BORDER;
    request_client_resize(w, new_cw, new_ch);

    int nx0, ny0, nx1, ny1;
    win_bbox(w, &nx0, &ny0, &nx1, &ny1);
    int ux0 = ox0 < nx0 ? ox0 : nx0;
    int uy0 = oy0 < ny0 ? oy0 : ny0;
    int ux1 = ox1 > nx1 ? ox1 : nx1;
    int uy1 = oy1 > ny1 ? oy1 : ny1;

    mouse_restore();
    redraw_region(ux0, uy0, ux1, uy1);
    mouse_draw();
    push_window_list();
}

static void unmaximize_window(struct window *w) {
    if (!w || !w->maximized) return;

    int ox0, oy0, ox1, oy1;
    win_bbox(w, &ox0, &oy0, &ox1, &oy1);

    w->x = w->restore_x;
    w->y = w->restore_y;
    w->w = w->restore_w;
    w->h = w->restore_h;
    w->maximized = 0;

    int new_cw = w->w - 2 * BORDER;
    int new_ch = w->h - TITLE_H - BORDER;
    request_client_resize(w, new_cw, new_ch);

    int nx0, ny0, nx1, ny1;
    win_bbox(w, &nx0, &ny0, &nx1, &ny1);
    int ux0 = ox0 < nx0 ? ox0 : nx0;
    int uy0 = oy0 < ny0 ? oy0 : ny0;
    int ux1 = ox1 > nx1 ? ox1 : nx1;
    int uy1 = oy1 > ny1 ? oy1 : ny1;

    mouse_restore();
    redraw_region(ux0, uy0, ux1, uy1);
    mouse_draw();
    push_window_list();
}

static void destroy_window(struct window *w) {
    if (!w || !w->used) return;

    int x0, y0, x1, y1;
    win_bbox(w, &x0, &y0, &x1, &y1);

    int tab_group = tab_group_of(w);
    int tab_seq = w->tab_seq;
    int was_max   = w->maximized;
    int was_active = (w->minimized == 0);

    if (w->kind == WM_KIND_POPUP) {
        send_event(w, WM_EV_CLOSE, 0, 0, 0, 0);
    } else if (w->ev_name[0]) {
        /* 窗口销毁后事件管道不再有人使用；不摘名字会永久占住
         * IPC_MAX_NAMED/IPC_MAX_PIPES（终端、FM、mui 应用都是每窗口一个）。 */
        pipe_unlink(w->ev_name);
    }

    if (w->event_w >= 0) pipe_close(w->event_w);

    if (w->map_addr) {
        sys_munmap(w->map_addr, w->map_size);
        w->map_addr = 0;
        w->map_size = 0;
    }
    if (w->shm_name[0]) sys_shm_unlink(w->shm_name);

    w->used = 0;
    w->event_w = -1;
    if (g_focus == w) set_focus(NULL);
    if (g_mouse_entered == w) g_mouse_entered = NULL;
    if (g_dragging == w) g_dragging = NULL;
    if (g_dc_win == w) drag_cache_invalidate();

    if (tab_group) {
        /* 关闭非活动 tab 时不要强行把第一个 tab 切出来；
         * 只有关闭当前可见 tab（或组里已经没有可见 tab）时
         * 才选择剩余 tab 接管窗口。 */
        int have_active = 0;
        for (int i = 0; i < MAX_WINDOWS; i++) {
            struct window *o = &g_wins[i];
            if (o->used && o != w && tab_group_of(o) == tab_group &&
                !o->minimized) {
                have_active = 1;
                break;
            }
        }

        if (was_active || !have_active) {
            struct window *next = tab_after(tab_group, tab_seq);
            if (next) {
                next->minimized = 0;
                next->z = g_next_z++;
                apply_maximized_state(next, was_max);
                if (!was_max) {
                    next->x = x0;
                    next->y = y0;
                }
                set_focus(next);
            }
        }
    }
    forget_window_buttons(w);

    mouse_restore();
    /* 改：接管窗口可能是全屏或窗口化，几何差异大——全屏重绘最稳。
     * 关闭 tab 不是热路径，代价可接受。 */
    redraw_region(0, 0, g_W, g_H);
    mouse_draw();
    push_window_list();
}

static void request_window_close(struct window *w) {
    if (!w || w->kind != WM_KIND_NORMAL || w->closing) return;
    send_event(w, WM_EV_CLOSE_REQUEST, 0, 0, 0, 0);
    w->closing = 1;
    w->close_tick = g_wm_tick;
}

static void make_window_preview(const struct wm_preview_request *req) {
    struct window *dock = find_by_kind(WM_KIND_DOCK);
    if (!dock || (uint32_t)dock->owner_pid != req->owner_pid ||
        req->width == 0 || req->height == 0 ||
        req->width > 320 || req->height > 180)
        return;

    struct window *source = NULL;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (g_wins[i].used && g_wins[i].id == req->win_id &&
            g_wins[i].kind == WM_KIND_NORMAL) {
            source = &g_wins[i];
            break;
        }
    }
    if (!source || !source->pixels || source->cw <= 0 || source->ch <= 0)
        return;

    uint32_t size = shm_total_size((int)req->width, (int)req->height);
    int shm_id = sys_shm_open(req->shm_name, size, 0);
    if (shm_id < 0) return;
    unsigned int addr = sys_mmap(0, size, PROT_READ | PROT_WRITE,
                                 MAP_SHARED, shm_id, 0);
    if ((int)addr <= 0) return;

    unsigned int *dst = (unsigned int*)(addr + SHM_HDR_SIZE);
    for (uint32_t y = 0; y < req->height; y++) {
        uint32_t sy = y * (uint32_t)source->ch / req->height;
        if (sy >= (uint32_t)source->ch) sy = (uint32_t)source->ch - 1;
        for (uint32_t x = 0; x < req->width; x++) {
            uint32_t sx = x * (uint32_t)source->cw / req->width;
            if (sx >= (uint32_t)source->cw) sx = (uint32_t)source->cw - 1;
            dst[y * req->width + x] = source->pixels[sy * source->cw + sx];
        }
    }
    __sync_synchronize();
    sys_munmap(addr, size);
    send_event(dock, WM_EV_PREVIEW_READY, source->id, 0, 0, 0);
}

static void handle_resize_request(struct wm_resize_request *req) {
    struct window *w = find_by_shm(req->old_shm);
    if (!w) return;

    /* 应用已回应尺寸协商，停止重发。 */
    w->rz_pending_cw = 0;
    w->rz_pending_ch = 0;

    int cw = (int)req->new_w;
    int ch = (int)req->new_h;

    if (w->min_w && cw < (int)w->min_w) cw = (int)w->min_w;
    if (w->min_h && ch < (int)w->min_h) ch = (int)w->min_h;
    if (w->max_w && cw > (int)w->max_w) cw = (int)w->max_w;
    if (w->max_h && ch > (int)w->max_h) ch = (int)w->max_h;

    if (cw == 0 || ch == 0) return;
    if (cw > 2048 || ch > 1536) return;

    int ox0, oy0, ox1, oy1;
    win_bbox(w, &ox0, &oy0, &ox1, &oy1);

    int shm_size = w->cmd_mode ? shm_total_size_cmd(cw, ch)
                               : shm_total_size(cw, ch);
    int shm_id = sys_shm_open(req->new_shm, shm_size, 0);
    if (shm_id < 0) return;

    unsigned int addr = sys_mmap(0, shm_size,
                             PROT_READ | PROT_WRITE,
                             MAP_SHARED, shm_id, 0);
    if ((int)addr <= 0) return;

    if (w->map_addr) {
        sys_munmap(w->map_addr, w->map_size);
        w->map_addr = 0;
        w->map_size = 0;
    }

    sys_shm_unlink(req->old_shm);

    w->cw = cw;
    w->ch = ch;
    if (w->kind == WM_KIND_NORMAL) {
        w->w = cw + 2 * BORDER;
        w->h = ch + TITLE_H + BORDER;
    } else {
        w->w = cw;
        w->h = ch;
    }
    strncpy(w->shm_name, req->new_shm, sizeof(w->shm_name) - 1);
    w->shm_idx = shm_id;
    w->shm = (struct shm_hdr*)addr;
    w->counter = &w->shm->counter;
    w->pixels = (unsigned int*)(addr + SHM_HDR_SIZE);
    if (w->cmd_mode)
        w->cmds = (struct draw_cmd_list*)shm_cmd_area((void*)addr, cw, ch);
    w->map_addr = addr;
    w->map_size = shm_size;
    w->last_seen = 0;

    /* 允许窗口位于屏幕外（例如被拖到边缘），不再强制夹回屏幕内。 */

    int nx0, ny0, nx1, ny1;
    win_bbox(w, &nx0, &ny0, &nx1, &ny1);

    int ux0 = ox0 < nx0 ? ox0 : nx0;
    int uy0 = oy0 < ny0 ? oy0 : ny0;
    int ux1 = ox1 > nx1 ? ox1 : nx1;
    int uy1 = oy1 > ny1 ? oy1 : ny1;

    mouse_restore();
    redraw_region(ux0, uy0, ux1, uy1);
    mouse_draw();
    wm_state_save();
}

static void cleanup_dead_windows(void) {
    uint32_t pids[64];
    int n = proc_list(pids, 64);

    for (int i = 0; i < MAX_WINDOWS; i++) {
        struct window *w = &g_wins[i];
        if (!w->used) continue;

        int alive = 0;
        for (int j = 0; j < n; j++) {
            if ((int)pids[j] == w->owner_pid) { alive = 1; break; }
        }
        if (alive) continue;

        destroy_window(w);
    }
}

/* ==================== 输入路由 ==================== */

static void route_mouse_move(int mx, int my) {
    struct window *target = NULL;

    struct window *login = find_by_kind(WM_KIND_LOGIN);
    if (login && mx >= login->x && mx < login->x + login->w &&
        my >= login->y && my < login->y + login->h)
        target = login;

    struct window *popup = find_by_kind(WM_KIND_POPUP);
    if (!target && popup && mx >= popup->x && mx < popup->x + popup->w &&
        my >= popup->y && my < popup->y + popup->h) {
        target = popup;
    }

    if (!target) {
        struct window *dock = find_by_kind_active(WM_KIND_DOCK);
        if (dock && mx >= dock->x && mx < dock->x + dock->w &&
            my >= dock->y && my < dock->y + dock->h) {
            target = dock;
        }
    }

    if (!target) {
        int best_z = -1;
        for (int i = 0; i < MAX_WINDOWS; i++) {
            struct window *w = &g_wins[i];
            if (!w->used || w->minimized || w->kind != WM_KIND_NORMAL) continue;
            if (!window_visible(w)) continue;
            if (mx >= w->x && mx < w->x + w->w &&
                my >= w->y && my < w->y + w->h) {
                if (w->z > best_z) { best_z = w->z; target = w; }
            }
        }
    }

    if (!target) {
        struct window *wall = find_by_kind_active(WM_KIND_WALLPAPER);
        if (wall) target = wall;
    }

    update_mouse_entered(target, mx, my);

    /* 悬停在窗口边框时切换成缩放光标。 */
    int edge = target ? resize_edge_at(target, mx, my) : 0;
    g_cursor_shape = edge ? resize_cursor_for(edge) : 0;

    if (target) {
        int cx = mx - cli_x(target);
        int cy = my - cli_y(target);
        send_event(target, WM_EV_MOUSE_MOVE, g_btn_state, cx, cy, g_mods);
    }
}

static void handle_mouse_press(int mx, int my,
                                struct window **drag_win,
                                int *drag_dx, int *drag_dy) {
    struct window *login = find_by_kind(WM_KIND_LOGIN);
    if (login && mx >= login->x && mx < login->x + login->w &&
        my >= login->y && my < login->y + login->h) {
        set_focus(login);
        g_mouse_down_win[0] = login;
        send_event(login, WM_EV_MOUSE_DOWN, WM_BTN_LEFT,
                   mx - cli_x(login), my - cli_y(login), g_mods);
        return;
    }

    struct window *popup = find_by_kind(WM_KIND_POPUP);
    if (popup) {
        if (mx >= popup->x && mx < popup->x + popup->w &&
            my >= popup->y && my < popup->y + popup->h) {
            int cx = mx - cli_x(popup);
            int cy = my - cli_y(popup);
            g_mouse_down_win[0] = popup;
            send_event(popup, WM_EV_MOUSE_DOWN, WM_BTN_LEFT, cx, cy, g_mods);
            return;
        }
        destroy_window(popup);
    }

    struct window *dock = find_by_kind_active(WM_KIND_DOCK);
    if (dock && mx >= dock->x && mx < dock->x + dock->w &&
        my >= dock->y && my < dock->y + dock->h) {
        int cx = mx - cli_x(dock);
        int cy = my - cli_y(dock);
        g_mouse_down_win[0] = dock;
        send_event(dock, WM_EV_MOUSE_DOWN, WM_BTN_LEFT, cx, cy, g_mods);
        return;
    }

    struct window *hit = NULL;
    int best_z = -1;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        struct window *w = &g_wins[i];
        if (!w->used || w->minimized || w->kind != WM_KIND_NORMAL) continue;
        if (!window_visible(w)) continue;
        if (mx >= w->x && mx < w->x + w->w &&
            my >= w->y && my < w->y + w->h) {
            if (w->z > best_z) { best_z = w->z; hit = w; }
        }
    }

    if (hit) {
        int need_full = (hit != g_focus);
        set_focus(hit);
        hit->z = g_next_z++;

        int by       = hit->y + (TITLE_H - CTRL_BTN_SIZE) / 2;
        int bx_close = hit->x + hit->w - CTRL_BTN_MARGIN - CTRL_BTN_SIZE;
        int bx_max   = bx_close - CTRL_BTN_GAP - CTRL_BTN_SIZE;
        int bx_min   = bx_max   - CTRL_BTN_GAP - CTRL_BTN_SIZE;

        if (my >= by && my < by + CTRL_BTN_SIZE) {
            if (mx >= bx_close && mx < bx_close + CTRL_BTN_SIZE) {
                send_event(hit, WM_EV_CLOSE_REQUEST, 0, 0, 0, 0);
                hit->closing = 1;
                hit->close_tick = g_wm_tick;
                return;
            }
            if (mx >= bx_max && mx < bx_max + CTRL_BTN_SIZE) {
                if (hit->maximized) unmaximize_window(hit);
                else                maximize_window(hit);
                if (need_full) {
                    mouse_restore();
                    redraw_region(0, 0, g_W, g_H);
                    mouse_draw();
                }
                return;
            }
            if (mx >= bx_min && mx < bx_min + CTRL_BTN_SIZE) {
                minimize_window(hit);
                return;
            }
        }

        /* 边框/角落缩放优先于标签与标题拖动。 */
        int edge = resize_edge_at(hit, mx, my);
        if (edge) {
            g_resizing = hit;
            g_rz_edge = edge;
            g_rz_mx = mx;
            g_rz_my = my;
            g_rz_x = hit->x;
            g_rz_y = hit->y;
            g_rz_w = hit->w;
            g_rz_h = hit->h;
            if (need_full) {
                mouse_restore();
                redraw_region(0, 0, g_W, g_H);
                mouse_draw();
            }
            return;
        }

        if (my >= hit->y && my < hit->y + TITLE_H && tab_group_of(hit)) {
            struct window *clicked = NULL;
            int close_hit = 0, plus_hit = 0;
            if (tab_hit_test(hit, mx, my, &clicked, &close_hit, &plus_hit)) {
                if (plus_hit) {
                    send_event(hit, WM_EV_NEW_TAB, 0, 0, 0, 0);
                } else if (clicked && close_hit) {
                    send_event(clicked, WM_EV_CLOSE_REQUEST, 0, 0, 0, 0);
                    clicked->closing = 1;
                    clicked->close_tick = g_wm_tick;
                } else if (clicked) {
                    activate_tab(clicked);
                }
                return;
            }
        }

        if (my >= hit->y && my < hit->y + TITLE_H) {
            if (!hit->maximized) {
                *drag_win = hit;
                *drag_dx = mx - hit->x;
                *drag_dy = my - hit->y;
            }
            if (need_full) {
                mouse_restore();
                redraw_region(0, 0, g_W, g_H);
                mouse_draw();
            }
            return;
        }

        int cx = mx - cli_x(hit);
        int cy = my - cli_y(hit);
        if (cx >= 0 && cx < hit->cw && cy >= 0 && cy < hit->ch) {
            g_mouse_down_win[0] = hit;
            send_event(hit, WM_EV_MOUSE_DOWN, WM_BTN_LEFT, cx, cy, g_mods);
        }
        if (need_full) {
            mouse_restore();
            redraw_region(0, 0, g_W, g_H);
            mouse_draw();
        }
        return;
    }

    struct window *wall = find_by_kind_active(WM_KIND_WALLPAPER);
    if (wall) {
        set_focus(NULL);
        int cx = mx - cli_x(wall);
        int cy = my - cli_y(wall);
        g_mouse_down_win[0] = wall;
        send_event(wall, WM_EV_MOUSE_DOWN, WM_BTN_LEFT, cx, cy, g_mods);
    }
}

static struct window *find_top_normal_window(int mx, int my) {
    struct window *hit = NULL;
    int best_z = -1;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        struct window *w = &g_wins[i];
        if (!w->used || w->minimized || !window_can_focus(w)) continue;
        if (!window_visible(w)) continue;
        if (mx >= w->x && mx < w->x + w->w &&
            my >= w->y && my < w->y + w->h) {
            if (w->z > best_z) { best_z = w->z; hit = w; }
        }
    }
    return hit;
}

static struct window *window_at(int mx, int my) {
    struct window *login = find_by_kind(WM_KIND_LOGIN);
    if (login && mx >= login->x && mx < login->x + login->w &&
        my >= login->y && my < login->y + login->h)
        return login;

    struct window *popup = find_by_kind(WM_KIND_POPUP);
    if (popup && mx >= popup->x && mx < popup->x + popup->w &&
        my >= popup->y && my < popup->y + popup->h)
        return popup;

    struct window *dock = find_by_kind_active(WM_KIND_DOCK);
    if (dock && mx >= dock->x && mx < dock->x + dock->w &&
        my >= dock->y && my < dock->y + dock->h)
        return dock;

    struct window *n = find_top_normal_window(mx, my);
    if (n) return n;

    return find_by_kind_active(WM_KIND_WALLPAPER);
}

static void handle_other_button_press(int mx, int my,
                                       uint32_t btn_mask, int btn_idx) {
    struct window *login = find_by_kind(WM_KIND_LOGIN);
    if (login && mx >= login->x && mx < login->x + login->w &&
        my >= login->y && my < login->y + login->h) {
        set_focus(login);
        g_mouse_down_win[btn_idx] = login;
        send_event(login, WM_EV_MOUSE_DOWN, btn_mask,
                   mx - cli_x(login), my - cli_y(login), g_mods);
        return;
    }

    struct window *popup = find_by_kind(WM_KIND_POPUP);
    if (popup) {
        if (mx >= popup->x && mx < popup->x + popup->w &&
            my >= popup->y && my < popup->y + popup->h) {
            int cx = mx - cli_x(popup);
            int cy = my - cli_y(popup);
            g_mouse_down_win[btn_idx] = popup;
            send_event(popup, WM_EV_MOUSE_DOWN, btn_mask, cx, cy, g_mods);
            return;
        }
        destroy_window(popup);
    }

    struct window *dock = find_by_kind_active(WM_KIND_DOCK);
    if (dock && mx >= dock->x && mx < dock->x + dock->w &&
        my >= dock->y && my < dock->y + dock->h) {
        int cx = mx - cli_x(dock);
        int cy = my - cli_y(dock);
        g_mouse_down_win[btn_idx] = dock;
        send_event(dock, WM_EV_MOUSE_DOWN, btn_mask, cx, cy, g_mods);
        return;
    }

    struct window *hit = find_top_normal_window(mx, my);
    if (hit) {
        int need_full = (hit != g_focus);
        set_focus(hit);
        hit->z = g_next_z++;

        int cx = mx - cli_x(hit);
        int cy = my - cli_y(hit);
        if (cx >= 0 && cx < hit->cw && cy >= 0 && cy < hit->ch) {
            g_mouse_down_win[btn_idx] = hit;
            send_event(hit, WM_EV_MOUSE_DOWN, btn_mask, cx, cy, g_mods);
        }
        if (need_full) {
            mouse_restore();
            redraw_region(0, 0, g_W, g_H);
            mouse_draw();
        }
        return;
    }

    struct window *wall = find_by_kind_active(WM_KIND_WALLPAPER);
    if (wall) {
        set_focus(NULL);
        int cx = mx - cli_x(wall);
        int cy = my - cli_y(wall);
        g_mouse_down_win[btn_idx] = wall;
        send_event(wall, WM_EV_MOUSE_DOWN, btn_mask, cx, cy, g_mods);
    }
}

static void handle_other_button_release(int mx, int my,
                                         uint32_t btn_mask, int btn_idx) {
    struct window *w = g_mouse_down_win[btn_idx];
    if (!w) return;
    g_mouse_down_win[btn_idx] = NULL;
    if (!w->used) return;
    if (!window_visible(w)) return;

    int cx = mx - cli_x(w);
    int cy = my - cli_y(w);
    send_event(w, WM_EV_MOUSE_UP, btn_mask, cx, cy, g_mods);
}

/* ==================== inbox ==================== */

static void handle_inbox(void) {
    while (g_inbox_rd >= 0 && pipe_avail(g_inbox_rd) >= 8) {
        uint32_t hdr[2];
        int n = pipe_read(g_inbox_rd, hdr, 8);
        if (n != 8) break;
        if (hdr[0] != WM_MAGIC) continue;

        if (hdr[1] == WM_REQ_CREATE) {
            struct wm_request req;
            req.magic = hdr[0];
            req.type = hdr[1];
            int rem = sizeof(req) - 8;
            if (pipe_avail(g_inbox_rd) < rem) break;
            if (pipe_read(g_inbox_rd, (char*)&req + 8, rem) != rem) break;
            make_app_window(&req);
        } else if (hdr[1] == WM_REQ_DESTROY) {
            struct wm_destroy_request req;
            req.magic = hdr[0];
            req.type = hdr[1];
            int rem = sizeof(req) - 8;
            if (pipe_avail(g_inbox_rd) < rem) break;
            if (pipe_read(g_inbox_rd, (char*)&req + 8, rem) != rem) break;
            struct window *w = find_by_shm(req.shm_name);
            if (w && w->kind != WM_KIND_LOGIN) destroy_window(w);
        } else if (hdr[1] == WM_REQ_WIN_ACTION) {
            struct wm_action_request req;
            req.magic = hdr[0];
            req.type = hdr[1];
            int rem = sizeof(req) - 8;
            if (pipe_avail(g_inbox_rd) < rem) break;
            if (pipe_read(g_inbox_rd, (char*)&req + 8, rem) != rem) break;

            struct window *w = NULL;
            for (int i = 0; i < MAX_WINDOWS; i++) {
                if (g_wins[i].used && g_wins[i].id == req.win_id) {
                    w = &g_wins[i];
                    break;
                }
            }
            if (!w || w->kind != WM_KIND_NORMAL) continue;
            if (req.action == WM_ACTION_CLOSE) {
                request_window_close(w);
                continue;
            }

            /* tab 组内部只有一个 tab 是可见的。任务栏里的 tab 条目
             * 必须走 activate_tab：否则 restore 只显示目标 tab，
             * 已经可见的 tab 不会被隐藏，造成两个 tab 叠在一起；
             * 而 minimize 当前 tab 会隐藏整个 tab 组。 */
            if (tab_group_of(w) != 0) {
                if (req.action == WM_ACTION_MINIMIZE ||
                    req.action == WM_ACTION_RESTORE ||
                    req.action == WM_ACTION_RAISE) {
                    activate_tab(w);
                } else if (req.action == WM_ACTION_MAXIMIZE) {
                    if (w->maximized) unmaximize_window(w);
                    else              maximize_window(w);
                }
            } else if (req.action == WM_ACTION_MINIMIZE) {
                minimize_window(w);
            } else if (req.action == WM_ACTION_RESTORE) {
                if (w->minimized) restore_window(w);
                else if (w->maximized) unmaximize_window(w);
            } else if (req.action == WM_ACTION_RAISE) {
                w->z = g_next_z++;
                set_focus(w);
                mouse_restore();
                redraw_region(w->x, w->y, w->x + w->w + 4, w->y + w->h + 4);
                mouse_draw();
            } else if (req.action == WM_ACTION_MAXIMIZE) {
                if (w->maximized) unmaximize_window(w);
                else              maximize_window(w);
            }
        } else if (hdr[1] == WM_REQ_RESIZE) {
            struct wm_resize_request req;
            req.magic = hdr[0];
            req.type = hdr[1];
            int rem = sizeof(req) - 8;
            if (pipe_avail(g_inbox_rd) < rem) break;
            if (pipe_read(g_inbox_rd, (char*)&req + 8, rem) != rem) break;
            handle_resize_request(&req);
        } else if (hdr[1] == WM_REQ_SET_ALPHA) {
            struct wm_set_alpha_request req;
            req.magic = hdr[0];
            req.type = hdr[1];
            int rem = sizeof(req) - 8;
            if (pipe_avail(g_inbox_rd) < rem) break;
            if (pipe_read(g_inbox_rd, (char*)&req + 8, rem) != rem) break;
            struct window *w = find_by_shm(req.shm_name);
            if (w && w->owner_pid == (int)req.owner_pid) {
                w->alpha = req.alpha > 255 ? 255 : req.alpha;
                /* content_alpha 缺省（或显式 WM_ALPHA_SAME）时与外框一致，
                 * 这样只关心整体透明度的客户端不用改代码。 */
                w->content_alpha = (req.content_alpha == WM_ALPHA_SAME)
                                   ? w->alpha
                                   : (req.content_alpha > 255
                                      ? 255 : req.content_alpha);
                wm_state_save();
                int x0, y0, x1, y1;
                win_bbox(w, &x0, &y0, &x1, &y1);
                mouse_restore();
                redraw_region(x0, y0, x1, y1);
                mouse_draw();
            }
        } else if (hdr[1] == WM_REQ_SET_SESSION) {
            struct wm_set_session_request req;
            req.magic = hdr[0];
            req.type = hdr[1];
            int rem = sizeof(req) - 8;
            if (pipe_avail(g_inbox_rd) < rem) break;
            if (pipe_read(g_inbox_rd, (char*)&req + 8, rem) != rem) break;
            /* 只有 init（PID 1）可以切换前台会话。 */
            if (req.owner_pid != 1) continue;
            if (g_active_session == req.session_id) continue;

            g_active_session = req.session_id;

            /* 重新选择新会话内最上层的可聚焦窗口。 */
            g_focus = NULL;
            for (int i = 0; i < MAX_WINDOWS; i++) {
                struct window *w = &g_wins[i];
                if (!w->used || w->minimized || !window_can_focus(w))
                    continue;
                if (!window_visible(w)) continue;
                if (!g_focus || w->z > g_focus->z) g_focus = w;
            }

            push_window_list();
            mouse_restore();
            redraw_region(0, 0, g_W, g_H);
            mouse_draw();
        } else if (hdr[1] == WM_REQ_PREVIEW) {
            struct wm_preview_request req;
            req.magic = hdr[0];
            req.type = hdr[1];
            int rem = sizeof(req) - 8;
            if (pipe_avail(g_inbox_rd) < rem) break;
            if (pipe_read(g_inbox_rd, (char*)&req + 8, rem) != rem) break;
            make_window_preview(&req);
        } else if (hdr[1] == WM_REQ_MOVE) {
            struct wm_move_request req;
            req.magic = hdr[0];
            req.type = hdr[1];
            int rem = sizeof(req) - 8;
            if (pipe_avail(g_inbox_rd) < rem) break;
            if (pipe_read(g_inbox_rd, (char*)&req + 8, rem) != rem) break;

            struct window *w = find_by_shm(req.shm_name);
            if (w && w->kind == WM_KIND_POPUP &&
                w->owner_pid == (int)req.owner_pid &&
                (w->x != req.x || w->y != req.y)) {
                int ox0, oy0, ox1, oy1;
                win_bbox(w, &ox0, &oy0, &ox1, &oy1);
                w->x = req.x;
                w->y = req.y;
                int nx0, ny0, nx1, ny1;
                win_bbox(w, &nx0, &ny0, &nx1, &ny1);

                int x0 = ox0 < nx0 ? ox0 : nx0;
                int y0 = oy0 < ny0 ? oy0 : ny0;
                int x1 = ox1 > nx1 ? ox1 : nx1;
                int y1 = oy1 > ny1 ? oy1 : ny1;

                mouse_restore();
                redraw_region(x0, y0, x1, y1);
                mouse_draw();
            }
        } else if (hdr[1] == WM_REQ_SET_CURSOR) {
            struct wm_set_cursor_request req;
            req.magic = hdr[0];
            req.type = hdr[1];
            int rem = sizeof(req) - 8;
            if (pipe_avail(g_inbox_rd) < rem) break;
            if (pipe_read(g_inbox_rd, (char*)&req + 8, rem) != rem) break;
            /* 同一进程可能拥有多个窗口（tab、文件管理器等），
             * 光标请求应作用于该进程的全部窗口，而不是第一个。 */
            for (int i = 0; i < MAX_WINDOWS; i++) {
                if (g_wins[i].used &&
                    g_wins[i].owner_pid == (int)req.owner_pid) {
                    g_wins[i].cursor = req.cursor;
                }
            }
        } else {
            continue;
        }
    }
}

/* ==================== main ==================== */

int main(int argc, char **argv) {
    (void)argc; (void)argv;

    struct fb_user_info info;
    if (fb_map(&info) < 0) { printf("wm: fb_map failed\n"); return 1; }
    if (info.bpp != 32) { printf("wm: bpp %u unsupported\n", info.bpp); return 1; }
    if (fb_claim() < 0) { printf("wm: fb_claim failed\n"); return 1; }
    if (input_claim() < 0) { printf("wm: input_claim failed\n"); return 1; }

    g_fb = (unsigned int*)info.addr;
    g_W  = info.width;
    g_H  = info.height;
    g_pitch_px = info.pitch / 4;

    unsigned int back_size = info.pitch * info.height;
    if (info.flags & FB_USER_DIRECT) {
        /* virtio-gpu 资源内存是普通可缓存 RAM：直接在上面合成，
         * 省掉每帧一次整片 g_back → g_fb 拷贝。 */
        g_back = g_fb;
        memset(g_back, 0, back_size);
        printf("wm: direct gpu framebuffer\n");
    } else {
        unsigned int back_addr = sys_mmap(0, back_size,
                                      PROT_READ | PROT_WRITE,
                                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if ((int)back_addr <= 0) { printf("wm: back mmap failed\n"); return 1; }
        g_back = (unsigned int*)back_addr;
        memset(g_back, 0, back_size);
    }

    unsigned int scratch_addr = sys_mmap(0, back_size,
                                     PROT_READ | PROT_WRITE,
                                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if ((int)scratch_addr > 0) g_scratch = (unsigned int*)scratch_addr;

    /* 拖动图层缓存：分配失败就不启用（拖动退回完整重绘）。 */
    unsigned int drag_addr = sys_mmap(0, back_size,
                                  PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if ((int)drag_addr > 0) g_drag_layer = (unsigned int*)drag_addr;
    else printf("wm: drag layer mmap failed, alpha drag uses slow path\n");

    reset_clip();
    draw_backend_bind_cpu(mark_flush);

    /* WM 重启时优先复用旧 inbox pipe：已有客户端的 write handle
     * 仍然有效，不需要重新注册。只有 pipe 不存在时才新建。 */
    g_inbox_rd = pipe_open(WM_INBOX_NAME, 0);
    if (g_inbox_rd < 0) {
        pipe_unlink(WM_INBOX_NAME);
        int inbox_fds[2];
        if (pipe_named(WM_INBOX_NAME, inbox_fds) < 0) {
            printf("wm: wm-inbox create failed\n");
            return 1;
        }
        g_inbox_rd = inbox_fds[0];
        pipe_close(inbox_fds[1]);
    }

    wm_font_load();
    wm_state_init();

    blit_back_to_fb(0, 0, g_W, g_H);
    redraw_region(0, 0, g_W, g_H);
    mouse_x = g_W / 2;
    mouse_y = g_H / 2;
    mouse_draw();
    printf("wm: ready\n");

    struct window *drag_win = NULL;
    int drag_dx = 0, drag_dy = 0;

    for (;;) {
        struct input_event ev;
        int have_last_mouse = 0;
        int last_mx = 0, last_my = 0;

        while (input_poll(&ev) == 0) {
            g_mods = ev.mods;

            if (ev.type == INPUT_KEY) {
                /* 全局热键：Ctrl+Alt+R / Ctrl+Alt+E 交给桌面（不要求桌面
                 * 处于焦点）。加上 WM_MOD_GLOBAL 让桌面把它和普通按键区分开，
                 * 并清掉窗口焦点，这样随后输入直接落到桌面的运行框里。 */
                if ((g_mods & (WM_MOD_CTRL | WM_MOD_ALT)) ==
                        (WM_MOD_CTRL | WM_MOD_ALT) &&
                    (ev.code == 'r' || ev.code == 'R' ||
                     ev.code == 'e' || ev.code == 'E')) {
                    struct window *wall = find_by_kind_active(WM_KIND_WALLPAPER);
                    if (wall && wall->event_w >= 0) {
                        set_focus(NULL);
                        send_event(wall, WM_EV_KEY, ev.code, 0, 0,
                                   g_mods | WM_MOD_GLOBAL);
                        continue;
                    }
                }

                struct window *kt = NULL;
                if (g_mods & WM_MOD_WIN) {
                    if (ev.code == 'r' || ev.code == 'R' ||
                        ev.code == 'e' || ev.code == 'E')
                        kt = find_by_kind_active(WM_KIND_WALLPAPER);
                }
                if (!kt) kt = g_focus;
                /* 失去前台会话的窗口不再接收键盘输入。 */
                if (kt && !window_visible(kt)) kt = NULL;
                if (!kt) kt = find_by_kind_active(WM_KIND_WALLPAPER);
                if (kt && kt->event_w >= 0) {
                    send_event(kt, WM_EV_KEY, ev.code, 0, 0, g_mods);
                }
            } else if (ev.type == INPUT_WHEEL) {
                struct window *wt = window_at(ev.x, ev.y);
                if (wt && wt->event_w >= 0) {
                    int cx = ev.x - cli_x(wt);
                    int cy = ev.y - cli_y(wt);
                    send_event(wt, WM_EV_WHEEL, ev.code, cx, cy, g_mods);
                }
            } else if (ev.type == INPUT_MOUSE_MOVE) {
                last_mx = ev.x;
                last_my = ev.y;
                have_last_mouse = 1;
            } else if (ev.type == INPUT_MOUSE_BTN) {
                uint32_t old = g_btn_state;
                uint32_t now = ev.code & 0x07;
                uint32_t pressed  = now & ~old;
                uint32_t released = old & ~now;
                g_btn_state = now;

                if (pressed & WM_BTN_LEFT) {
                    handle_mouse_press(ev.x, ev.y,
                                       &drag_win, &drag_dx, &drag_dy);
                }
                if (released & WM_BTN_LEFT) {
                    if (g_resizing) {
                        finish_resize();
                    } else if (drag_win) {
                        drag_win = NULL;
                        g_dragging = NULL;
                        /* 图层只在一次拖动内有效：松手后应用可能立刻
                         * 重绘，缓存内容就过期了。 */
                        drag_cache_invalidate();
                    } else if (g_mouse_down_win[0]) {
                        struct window *src = g_mouse_down_win[0];
                        struct window *dst = window_at(ev.x, ev.y);
                        uint32_t up_extra = g_mods;
                        if (dst && dst != src) up_extra |= WM_MOD_DROP_OUTSIDE;

                        if (src->used) {
                            int cx = ev.x - cli_x(src);
                            int cy = ev.y - cli_y(src);
                            send_event(src, WM_EV_MOUSE_UP,
                                       WM_BTN_LEFT, cx, cy, up_extra);
                        }
                        g_mouse_down_win[0] = NULL;

                        if (dst && dst != src && dst->used &&
                            (dst->kind == WM_KIND_NORMAL ||
                             dst->kind == WM_KIND_WALLPAPER)) {
                            int dx = ev.x - cli_x(dst);
                            int dy = ev.y - cli_y(dst);
                            send_event(dst, WM_EV_DROP, 0, dx, dy, g_mods);
                        }
                    }
                }

                if (pressed & WM_BTN_RIGHT) {
                    handle_other_button_press(ev.x, ev.y,
                                              WM_BTN_RIGHT, 1);
                }
                if (released & WM_BTN_RIGHT) {
                    handle_other_button_release(ev.x, ev.y,
                                                WM_BTN_RIGHT, 1);
                }

                if (pressed & WM_BTN_MIDDLE) {
                    handle_other_button_press(ev.x, ev.y,
                                              WM_BTN_MIDDLE, 2);
                }
                if (released & WM_BTN_MIDDLE) {
                    handle_other_button_release(ev.x, ev.y,
                                                WM_BTN_MIDDLE, 2);
                }
            }
        }

        if (have_last_mouse) {
            if (g_resizing) {
                apply_resize(last_mx, last_my);
            } else if (drag_win) {
                int nx = last_mx - drag_dx;
                int ny = last_my - drag_dy;

                /* 允许窗口拖出屏幕，但始终保留一块标题栏便于再抓回来。 */
                if (nx > (int)g_W - 48) nx = (int)g_W - 48;
                if (nx + drag_win->w < 48) nx = 48 - drag_win->w;
                if (ny > (int)g_H - dock_height() - 8)
                    ny = (int)g_H - dock_height() - 8;
                if (ny < -(TITLE_H - 8)) ny = -(TITLE_H - 8);

                if (nx != drag_win->x || ny != drag_win->y) {
                    drag_window_move(drag_win, nx, ny, last_mx, last_my);
                } else if (last_mx != mouse_x || last_my != mouse_y) {
                    mouse_restore();
                    mouse_x = last_mx;
                    mouse_y = last_my;
                    mouse_draw();
                }
            } else {
                if (last_mx != mouse_x || last_my != mouse_y) {
                    mouse_restore();
                    mouse_x = last_mx;
                    mouse_y = last_my;
                    mouse_draw();
                }
                route_mouse_move(last_mx, last_my);
            }
        }

        handle_inbox();

        for (int i = 0; i < MAX_WINDOWS; i++) {
            struct window *w = &g_wins[i];
            if (!w->used || !w->closing) continue;
            if (g_wm_tick - w->close_tick > 500) {
                destroy_window(w);
            }
        }

        int mouse_hidden = (mouse_prev_x < 0);
        for (int i = 0; i < MAX_WINDOWS; i++) {
            struct window *w = &g_wins[i];
            if (!w->used) continue;
            if (!window_visible(w)) {
                /* 非前台会话的窗口保留内容，但丢弃本拍到合成队列。 */
                w->last_seen = *w->counter;
                if (w->shm) shm_clear_pub(w);
                continue;
            }
            if (w->minimized) { w->last_seen = *w->counter; shm_clear_pub(w); continue; }

            /* 拖动/缩放期间画面由像素搬移快路径维护。此时若再处理
             * 应用的整块脏区，会反复重绘壁纸和下方窗口，造成卡顿。
             * 保留 pub，等手势结束后的下一轮一次性合成。 */
            if (drag_win || g_resizing) continue;

            uint32_t c = *w->counter;

            int pub_empty = 1;
            if (w->shm)
                pub_empty = (w->shm->pub_x0 == SHM_DIRTY_EMPTY);
            if (c == w->last_seen && pub_empty) continue;
            w->last_seen = c;
            if (!w->shm) continue;

            uint32_t dx0 = w->shm->pub_x0;
            uint32_t dy0 = w->shm->pub_y0;
            uint32_t dx1 = w->shm->pub_x1;
            uint32_t dy1 = w->shm->pub_y1;

            int cw = cli_w(w);
            int ch = cli_h(w);
            /* 交互缩放期间应用仍按旧尺寸发布脏区，必须裁剪到当前可视客户区，
             * 否则会把内容画到窗口外。 */
            int vis_w = cw, vis_h = ch;
            if (w->kind == WM_KIND_NORMAL) {
                vis_w = w->w - 2 * BORDER;
                vis_h = w->h - TITLE_H - BORDER;
                if (vis_w < 0) vis_w = 0;
                if (vis_h < 0) vis_h = 0;
            }

            if (dx0 == SHM_DIRTY_EMPTY || dx1 <= dx0 || dy1 <= dy0) {
                dx0 = 0; dy0 = 0; dx1 = vis_w; dy1 = vis_h;
            }
            if (dx0 >= (uint32_t)vis_w || dy0 >= (uint32_t)vis_h) {
                w->shm->pub_x0 = SHM_DIRTY_EMPTY;
                continue;
            }
            if (dx1 > (uint32_t)vis_w) dx1 = vis_w;
            if (dy1 > (uint32_t)vis_h) dy1 = vis_h;
            if (dx1 <= dx0 || dy1 <= dy0) {
                w->shm->pub_x0 = SHM_DIRTY_EMPTY;
                continue;
            }

            int sx0 = cli_x(w) + dx0;
            int sy0 = cli_y(w) + dy0;
            int sx1 = cli_x(w) + dx1;
            int sy1 = cli_y(w) + dy1;

            /* 半透明窗口必须走完整合成：直接把应用像素 memcpy 进合成缓冲
             * 会把之前混合好的桌面覆盖掉，表现就是"拖动几次后透明度丢失、
             * 直接变成不透明"。 */
            int translucent = (eff_alpha(w->alpha) < 255 ||
                               eff_alpha(w->content_alpha) < 255 ||
                               w->cmd_mode);
            int occluded = translucent ? 1 : 0;
            for (int j = 0; j < MAX_WINDOWS; j++) {
                struct window *o = &g_wins[j];
                if (!o->used || o == w || o->minimized) continue;
                if (!window_visible(o)) continue;
                if (layer_of(o) < layer_of(w)) continue;
                if (layer_of(o) == layer_of(w) && o->z <= w->z) continue;
                if (o->x >= sx1 || o->x + o->w <= sx0) continue;
                if (o->y >= sy1 || o->y + o->h <= sy0) continue;
                occluded = 1;
                break;
            }

            if (!mouse_hidden && mouse_prev_x >= 0 &&
                mouse_intersects_rect(sx0, sy0, sx1, sy1)) {
                mouse_restore();
                mouse_hidden = 1;
            }

            if (occluded) {
                redraw_region(sx0, sy0, sx1, sy1);
            } else {
                for (uint32_t y = dy0; y < dy1; y++) {
                    unsigned int *dst = g_back + (cli_y(w) + y) * g_pitch_px
                                       + cli_x(w) + dx0;
                    unsigned int *src = w->pixels + y * cw + dx0;
                    memcpy(dst, src, (dx1 - dx0) * 4);
                }
                blit_back_to_fb(sx0, sy0, sx1, sy1);
            }

            w->shm->pub_x0 = SHM_DIRTY_EMPTY;
            w->shm->pub_y0 = 0;
            w->shm->pub_x1 = 0;
            w->shm->pub_y1 = 0;
        }

        if (mouse_hidden) mouse_draw();

        if (g_dirty_n > 0) {
            fb_flush_rects(g_dirty, g_dirty_n);
            g_dirty_n = 0;
        }

        static int check_cnt = 0;
        if (++check_cnt >= 100) {
            check_cnt = 0;
            cleanup_dead_windows();
        }

        g_wm_tick++;

        /* 尺寸协商重试：应用忙时可能错过 WM_EV_RESIZE，约每 0.5 秒
         * 重发一次（上限 40 次），避免最大化后内容区永久留黑。 */
        for (int i = 0; i < MAX_WINDOWS; i++) {
            struct window *rw = &g_wins[i];
            if (!rw->used || rw->rz_pending_cw <= 0) continue;
            if (g_wm_tick - rw->rz_tick < 250) continue;
            if (++rw->rz_tries > 40) {
                rw->rz_pending_cw = 0;
                rw->rz_pending_ch = 0;
                continue;
            }
            rw->rz_tick = g_wm_tick;
            send_event(rw, WM_EV_RESIZE, (uint32_t)rw->rz_pending_cw, 0, 0,
                       (uint32_t)rw->rz_pending_ch);
        }

        sys_sleep_ms(2);
    }

    return 0;
}