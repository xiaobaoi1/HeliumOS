#ifndef LIBDRAW_BACKEND_H
#define LIBDRAW_BACKEND_H

/* 渲染后端抽象（阶段 5）：CPU 后端先行，未来 GPU 后端只替换这一层。
 *
 * WM 不再直接写 framebuffer：上屏走 backend->present，脏区提交走
 * backend->flush。所有绘制（矩形/文字/图片）仍然经 draw_target，
 * 因为 CPU 后端的实现就是 libdraw 的软件路径；GPU 后端只需把
 * present/draw 换成硬件命令。
 */

#include <stdint.h>
#include "libdraw/draw.h"

struct draw_backend {
    const char *name;

    /* 把合成缓冲的一块矩形送到显示设备 */
    void (*present)(uint32_t *back, uint32_t *fb, int stride,
                    int x0, int y0, int x1, int y1);
    /* 通知设备该区域已更新（virtio-gpu 脏区提交） */
    void (*flush)(int x0, int y0, int x1, int y1);
    /* 可选：后端自己的矩形填充（GPU 可直接下发） */
    void (*fill_rect)(struct draw_target *t, int x, int y, int w, int h,
                      uint32_t argb);
};

/* 绑定 CPU 后端。flush_cb 可为 NULL（无脏区机制时）。 */
void draw_backend_bind_cpu(void (*flush_cb)(int, int, int, int));

const struct draw_backend *draw_backend_current(void);

#endif /* LIBDRAW_BACKEND_H */
