#include "methylui/mui_context.h"
#include "methylui/mui_theme.h"
#include "methylui/mui_font.h"
#include "syscall.h"
#include "stdio.h"
#include "string.h"
#include <stdint.h>

/* 根容器默认背景绘制 */
static void default_root_paint(struct mui_widget *w, struct mui_surface *s,
                               int ax, int ay) {
    mui_fill(s, ax, ay, w->w, w->h, MUI3_COL_BG);
}

static void set_focus(struct mui_context *ctx, struct mui_widget *w) {
    if (ctx->focus == w) return;
    if (ctx->focus) {
        ctx->focus->focused = 0;
        ctx->focus->dirty = 1;
        if (ctx->focus->on_focus_out) ctx->focus->on_focus_out(ctx->focus);
    }
    ctx->focus = w;
    if (w) {
        w->focused = 1;
        w->dirty = 1;
        if (w->on_focus_in) w->on_focus_in(w);
    }
}

int mui_context_init(struct mui_context *ctx,
                     const char *title,
                     const char *shm_name,
                     const char *ev_name,
                     int w, int h,
                     int min_w, int min_h,
                     int max_w, int max_h) {
    if (!ctx) return -1;
    memset(ctx, 0, sizeof(*ctx));

    mui_font_load();

    ctx->ev_rd = -1;
    ctx->inbox_w = -1;
    ctx->cw = w;
    ctx->ch = h;
    ctx->bg_color = MUI3_COL_BG;

    strncpy(ctx->shm_name, shm_name, sizeof(ctx->shm_name) - 1);
    strncpy(ctx->ev_name, ev_name, sizeof(ctx->ev_name) - 1);

    int shm_size = shm_total_size(w, h);
    int shm_id = sys_shm_open(shm_name, shm_size, 0);
    if (shm_id < 0) return -1;

    unsigned int addr = sys_mmap(0, shm_size,
                             PROT_READ | PROT_WRITE,
                             MAP_SHARED, shm_id, 0);
    if ((int)addr <= 0) {
        sys_shm_unlink(shm_name);
        return -1;
    }

    ctx->hdr = (struct shm_hdr*)addr;
    ctx->pixels = (unsigned int*)(addr + SHM_HDR_SIZE);
    memset(ctx->pixels, 0, w * h * 4);
    ctx->hdr->counter = 0;
    ctx->hdr->cur_x0 = SHM_DIRTY_EMPTY; ctx->hdr->cur_y0 = 0;
    ctx->hdr->cur_x1 = 0; ctx->hdr->cur_y1 = 0;
    ctx->hdr->pub_x0 = SHM_DIRTY_EMPTY; ctx->hdr->pub_y0 = 0;
    ctx->hdr->pub_x1 = 0; ctx->hdr->pub_y1 = 0;

    ctx->surface.pixels = ctx->pixels;
    ctx->surface.w = w;
    ctx->surface.h = h;
    ctx->surface.hdr = ctx->hdr;

    pipe_unlink(ev_name);
    int fds[2];
    if (pipe_named(ev_name, fds) < 0) {
        /* 失败也要把已经建好的 shm 收回，否则每次失败都漏一个 shm 对象 */
        sys_munmap(addr, shm_size);
        sys_shm_unlink(shm_name);
        return -1;
    }
    ctx->ev_rd = fds[0];
    pipe_close(fds[1]);

    ctx->inbox_w = pipe_open(WM_INBOX_NAME, 1);
    if (ctx->inbox_w < 0) {
        pipe_close(ctx->ev_rd);
        ctx->ev_rd = -1;
        pipe_unlink(ev_name);
        sys_munmap(addr, shm_size);
        sys_shm_unlink(shm_name);
        return -1;
    }

    struct wm_request req;
    memset(&req, 0, sizeof(req));
    req.magic = WM_MAGIC;
    req.type  = WM_REQ_CREATE;
    req.kind  = WM_KIND_NORMAL;
    req.x = 24; req.y = 32;
    req.w = w; req.h = h;
    req.min_w = min_w; req.min_h = min_h;
    req.max_w = max_w; req.max_h = max_h;
    req.owner_pid = proc_getpid();
    strncpy(req.shm_name, shm_name, sizeof(req.shm_name) - 1);
    strncpy(req.ev_name, ev_name, sizeof(req.ev_name) - 1);
    strncpy(req.title, title ? title : "", sizeof(req.title) - 1);
    if (pipe_write(ctx->inbox_w, &req, sizeof(req)) != sizeof(req)) {
        pipe_close(ctx->ev_rd);
        ctx->ev_rd = -1;
        pipe_close(ctx->inbox_w);
        ctx->inbox_w = -1;
        pipe_unlink(ev_name);
        sys_munmap(addr, shm_size);
        sys_shm_unlink(shm_name);
        return -1;
    }

    return 0;
}

void mui_context_destroy(struct mui_context *ctx) {
    if (!ctx) return;

    if (ctx->inbox_w >= 0) {
        struct wm_destroy_request dr;
        dr.magic = WM_MAGIC;
        dr.type  = WM_REQ_DESTROY;
        dr.owner_pid = proc_getpid();
        strncpy(dr.shm_name, ctx->shm_name, sizeof(dr.shm_name) - 1);
        pipe_write(ctx->inbox_w, &dr, sizeof(dr));
    }

    if (ctx->ev_rd >= 0) pipe_close(ctx->ev_rd);
    if (ctx->ev_name[0]) pipe_unlink(ctx->ev_name);
    if (ctx->inbox_w >= 0) pipe_close(ctx->inbox_w);
    if (ctx->hdr)
        sys_munmap((unsigned int)ctx->hdr, shm_total_size(ctx->cw, ctx->ch));
    if (ctx->shm_name[0]) sys_shm_unlink(ctx->shm_name);

    ctx->ev_rd = -1;
    ctx->inbox_w = -1;
    ctx->hdr = NULL;
    ctx->pixels = NULL;
    ctx->root = NULL;
    ctx->ev_name[0] = '\0';
    ctx->shm_name[0] = '\0';
}

static void dispatch_mouse_move(struct mui_context *ctx, int x, int y) {
    struct mui_widget *hit = mui_widget_hit_test(ctx->root, x, y);

    if (hit != ctx->hover) {
        if (ctx->hover) {
            ctx->hover->hover = 0;
            ctx->hover->dirty = 1;
            if (ctx->hover->on_mouse_leave) ctx->hover->on_mouse_leave(ctx->hover);
        }
        ctx->hover = hit;
        if (hit) {
            hit->hover = 1;
            hit->dirty = 1;
            if (hit->on_mouse_enter) hit->on_mouse_enter(hit);
        }
    }

    if (hit && hit->on_mouse_move) {
        int lx = x - mui_widget_abs_x(hit);
        int ly = y - mui_widget_abs_y(hit);
        hit->on_mouse_move(hit, lx, ly);
    }
}

static void dispatch_mouse_down(struct mui_context *ctx, int x, int y, int btn) {
    struct mui_widget *hit = mui_widget_hit_test(ctx->root, x, y);
    ctx->pressed = hit;

    if (hit) {
        hit->pressed = 1;
        hit->dirty = 1;
        if (hit->focusable) set_focus(ctx, hit);

        int lx = x - mui_widget_abs_x(hit);
        int ly = y - mui_widget_abs_y(hit);
        if (hit->on_mouse_down) hit->on_mouse_down(hit, lx, ly, btn);
    }
}

static void dispatch_mouse_up(struct mui_context *ctx, int x, int y, int btn) {
    struct mui_widget *hit = mui_widget_hit_test(ctx->root, x, y);
    struct mui_widget *pressed = ctx->pressed;
    ctx->pressed = NULL;

    if (pressed) {
        pressed->pressed = 0;
        pressed->dirty = 1;
    }

    if (hit && hit == pressed) {
        int lx = x - mui_widget_abs_x(hit);
        int ly = y - mui_widget_abs_y(hit);
        if (hit->on_mouse_up) hit->on_mouse_up(hit, lx, ly, btn);
    }
}

static void dispatch_key(struct mui_context *ctx, int key) {
    if (ctx->focus && ctx->focus->on_key)
        ctx->focus->on_key(ctx->focus, key);
}

/* WM 在最大化/还原或用户拖拽边框后通知客户区新尺寸。
 * 应用需要按新尺寸重建 shm，再通过 WM_REQ_RESIZE 交换给 WM：
 * WM 负责回收旧 shm 名字，应用只解除自己的映射。 */
static void resize_buffers(struct mui_context *ctx, int new_w, int new_h) {
    if (new_w <= 0 || new_h <= 0) return;
    if (new_w > 2048 || new_h > 1536) return;
    if (new_w == ctx->cw && new_h == ctx->ch) return;

    char new_name[32];
    snprintf(new_name, sizeof(new_name), "mui-%d-%d",
             proc_getpid(), ++ctx->shm_gen);

    int size = shm_total_size(new_w, new_h);
    int id = sys_shm_open(new_name, size, 0);
    if (id < 0) return;
    unsigned int addr = sys_mmap(0, size, PROT_READ | PROT_WRITE,
                                 MAP_SHARED, id, 0);
    if ((int)addr <= 0) {
        sys_shm_unlink(new_name);
        return;
    }

    struct shm_hdr *nh = (struct shm_hdr*)addr;
    nh->counter = 0;
    nh->cur_x0 = SHM_DIRTY_EMPTY; nh->cur_y0 = 0;
    nh->cur_x1 = 0; nh->cur_y1 = 0;
    nh->pub_x0 = SHM_DIRTY_EMPTY; nh->pub_y0 = 0;
    nh->pub_x1 = 0; nh->pub_y1 = 0;
    unsigned int *np = (unsigned int*)(addr + SHM_HDR_SIZE);
    /* 先铺应用背景色：WM 收到请求前若提前合成这块区域，也不会闪黑 */
    for (int i = 0; i < new_w * new_h; i++) np[i] = ctx->bg_color;

    struct wm_resize_request req;
    memset(&req, 0, sizeof(req));
    req.magic = WM_MAGIC;
    req.type = WM_REQ_RESIZE;
    req.owner_pid = proc_getpid();
    strncpy(req.old_shm, ctx->shm_name, sizeof(req.old_shm) - 1);
    strncpy(req.new_shm, new_name, sizeof(req.new_shm) - 1);
    req.new_w = (uint32_t)new_w;
    req.new_h = (uint32_t)new_h;
    if (pipe_write(ctx->inbox_w, &req, sizeof(req)) != sizeof(req)) {
        sys_munmap(addr, size);
        sys_shm_unlink(new_name);
        return;
    }

    if (ctx->hdr)
        sys_munmap((unsigned int)ctx->hdr, shm_total_size(ctx->cw, ctx->ch));

    ctx->hdr = nh;
    ctx->pixels = np;
    ctx->cw = new_w;
    ctx->ch = new_h;
    strncpy(ctx->shm_name, new_name, sizeof(ctx->shm_name) - 1);
    ctx->shm_name[sizeof(ctx->shm_name) - 1] = '\0';

    ctx->surface.pixels = np;
    ctx->surface.w = new_w;
    ctx->surface.h = new_h;
    ctx->surface.hdr = nh;

    if (ctx->root) {
        ctx->root->w = new_w;
        ctx->root->h = new_h;
        ctx->root->dirty = 1;
    }
    ctx->hover = NULL;
    ctx->pressed = NULL;
    mui_context_paint(ctx);
}

void mui_context_dispatch(struct mui_context *ctx, struct wm_event *ev) {
    if (ctx->overlay && ctx->overlay_active && ctx->overlay_active(ctx->overlay)) {
        if (ctx->overlay_dispatch)
            ctx->overlay_dispatch(ctx->overlay, ev);
        return;
    }
    switch (ev->type) {
        case WM_EV_MOUSE_MOVE:
            dispatch_mouse_move(ctx, ev->x, ev->y);
            break;
        case WM_EV_MOUSE_DOWN:
            dispatch_mouse_down(ctx, ev->x, ev->y, (int)ev->code);
            break;
        case WM_EV_MOUSE_UP:
            dispatch_mouse_up(ctx, ev->x, ev->y, (int)ev->code);
            break;
        case WM_EV_MOUSE_LEAVE:
            /* 鼠标移出窗口，清除所有 hover 状态 */
            if (ctx->hover) {
                ctx->hover->hover = 0;
                ctx->hover->dirty = 1;
                if (ctx->hover->on_mouse_leave) ctx->hover->on_mouse_leave(ctx->hover);
                ctx->hover = NULL;
            }
            break;
        case WM_EV_WHEEL: {
            struct mui_widget *hit = mui_widget_hit_test(ctx->root, ev->x, ev->y);
            if (hit && hit->on_wheel) hit->on_wheel(hit, (int)ev->code);
            break;
        }
        case WM_EV_KEY:
            dispatch_key(ctx, (int)ev->code);
            break;
        case WM_EV_CLOSE_REQUEST:
            ctx->close_requested = 1;
            break;
        case WM_EV_RESIZE:
            resize_buffers(ctx, (int)ev->code, (int)ev->extra);
            break;
        default:
            break;
    }
}

void mui_context_pump(struct mui_context *ctx) {
    /* 事件处理里可能再次触发 paint/刷新并重入 pump，这里直接返回，
     * 由外层循环继续把剩余事件取完。 */
    static int in_pump;
    if (!ctx || ctx->ev_rd < 0 || in_pump) return;

    in_pump = 1;
    struct wm_event ev;
    while (pipe_avail(ctx->ev_rd) >= (int)sizeof(ev)) {
        int n = pipe_read(ctx->ev_rd, &ev, sizeof(ev));
        if (n != sizeof(ev)) break;
        mui_context_dispatch(ctx, &ev);
    }
    in_pump = 0;
}

void mui_context_paint(struct mui_context *ctx) {
    if (!ctx || !ctx->root) return;

    if (ctx->root->dirty) {
        if (!ctx->root->on_paint)
            ctx->root->on_paint = default_root_paint;
    }

    mui_widget_paint(ctx->root, &ctx->surface, 0, 0);

    if (ctx->overlay && ctx->overlay_active && ctx->overlay_active(ctx->overlay) &&
        ctx->overlay_paint)
        ctx->overlay_paint(ctx->overlay, &ctx->surface, ctx->cw, ctx->ch);

    /* 只要有新的 cur，就尝试发布或合并到 pub */
    if (ctx->hdr->cur_x0 != SHM_DIRTY_EMPTY &&
        ctx->hdr->cur_x1 > ctx->hdr->cur_x0) {
        
        /* 如果 pub 为空，直接赋值 */
        if (ctx->hdr->pub_x0 == SHM_DIRTY_EMPTY ||
            ctx->hdr->pub_x1 <= ctx->hdr->pub_x0) {
            ctx->hdr->pub_x0 = ctx->hdr->cur_x0;
            ctx->hdr->pub_y0 = ctx->hdr->cur_y0;
            ctx->hdr->pub_x1 = ctx->hdr->cur_x1;
            ctx->hdr->pub_y1 = ctx->hdr->cur_y1;
        } else {
            /* 如果 pub 非空，合并 cur 到 pub！(解决死锁的关键) */
            if (ctx->hdr->cur_x0 < ctx->hdr->pub_x0) ctx->hdr->pub_x0 = ctx->hdr->cur_x0;
            if (ctx->hdr->cur_y0 < ctx->hdr->pub_y0) ctx->hdr->pub_y0 = ctx->hdr->cur_y0;
            if (ctx->hdr->cur_x1 > ctx->hdr->pub_x1) ctx->hdr->pub_x1 = ctx->hdr->cur_x1;
            if (ctx->hdr->cur_y1 > ctx->hdr->pub_y1) ctx->hdr->pub_y1 = ctx->hdr->cur_y1;
        }

        /* 无论哪种情况，都增加 counter 唤醒 WM */
        ctx->hdr->counter++;

        /* 清空 cur */
        ctx->hdr->cur_x0 = SHM_DIRTY_EMPTY;
        ctx->hdr->cur_y0 = 0;
        ctx->hdr->cur_x1 = 0;
        ctx->hdr->cur_y1 = 0;
    }
}

void mui_context_run(struct mui_context *ctx) {
    for (;;) {
        struct wm_event ev;
        while (pipe_avail(ctx->ev_rd) >= (int)sizeof(ev)) {
            int n = pipe_read(ctx->ev_rd, &ev, sizeof(ev));
            if (n != sizeof(ev)) break;
            
            mui_context_dispatch(ctx, &ev);
            
            /* 如果是交互事件，立即重绘，确保按下高亮、悬停消失能被 WM 及时看到 */
            if (ev.type == WM_EV_MOUSE_MOVE ||
                ev.type == WM_EV_MOUSE_DOWN ||
                ev.type == WM_EV_MOUSE_UP ||
                ev.type == WM_EV_MOUSE_LEAVE ||
                ev.type == WM_EV_KEY) {
                mui_context_paint(ctx);
            }
        }

        if (ctx->close_requested) {
            if (!ctx->on_close || ctx->on_close(ctx) == 0)
                return;
            ctx->close_requested = 0;
        }

        mui_context_paint(ctx);
        sys_sleep_ms(1);
    }
}