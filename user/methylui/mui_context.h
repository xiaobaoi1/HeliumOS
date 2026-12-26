#ifndef METHYLUI_CONTEXT_H
#define METHYLUI_CONTEXT_H

#include "methylui/mui_widget.h"
#include "wm_proto.h"

struct mui_context {
    char shm_name[32];
    char ev_name[32];
    int  ev_rd;
    int  inbox_w;

    struct shm_hdr *hdr;
    unsigned int   *pixels;
    int             cw, ch;
    int             shm_gen;    /* resize 时用于生成唯一的 shm 名字 */

    struct mui_surface surface;

    struct mui_widget *root;

    struct mui_widget *hover;
    struct mui_widget *pressed;
    struct mui_widget *focus;

    unsigned int bg_color;

    int close_requested;
    /* 返回 0 允许关闭，非 0 拒绝。NULL 表示总是允许。 */
    int (*on_close)(struct mui_context *ctx);

    /* 覆盖层（ContentDialog / TeachingTip / MenuFlyout 等）。
     * overlay_active 非 0 时输入只派发给 overlay；paint 在控件树之后。 */
    void *overlay;
    int (*overlay_active)(void *overlay);
    int (*overlay_paint)(void *overlay, struct mui_surface *s, int cw, int ch);
    int (*overlay_dispatch)(void *overlay, struct wm_event *ev);
};

int  mui_context_init(struct mui_context *ctx,
                      const char *title,
                      const char *shm_name,
                      const char *ev_name,
                      int w, int h,
                      int min_w, int min_h,
                      int max_w, int max_h);

void mui_context_destroy(struct mui_context *ctx);

void mui_context_dispatch(struct mui_context *ctx, struct wm_event *ev);
/* 非阻塞地处理一遍已排队事件（长任务期间调用，保证 resize/关闭及时生效）。 */
void mui_context_pump(struct mui_context *ctx);
void mui_context_paint(struct mui_context *ctx);

void mui_context_run(struct mui_context *ctx);

#endif