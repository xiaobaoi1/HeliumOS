/* libdraw/backend.c —— CPU 后端实现。 */
#include "libdraw/backend.h"
#include "string.h"

static void cpu_flush_stub(int x0, int y0, int x1, int y1) {
    (void)x0; (void)y0; (void)x1; (void)y1;
}

static void (*g_flush_cb)(int, int, int, int) = cpu_flush_stub;

static void cpu_present(uint32_t *back, uint32_t *fb, int stride,
                        int x0, int y0, int x1, int y1) {
    if (!back || !fb || back == fb) return;   /* 直写模式无需拷贝 */
    if (x1 <= x0 || y1 <= y0) return;
    for (int y = y0; y < y1; y++) {
        memcpy(fb + (size_t)y * stride + x0,
               back + (size_t)y * stride + x0,
               (size_t)(x1 - x0) * sizeof(uint32_t));
    }
}

static void cpu_flush(int x0, int y0, int x1, int y1) {
    g_flush_cb(x0, y0, x1, y1);
}

static void cpu_fill_rect(struct draw_target *t, int x, int y, int w, int h,
                          uint32_t argb) {
    draw_fill_rect(t, x, y, w, h, argb);
}

static const struct draw_backend g_cpu_backend = {
    "cpu",
    cpu_present,
    cpu_flush,
    cpu_fill_rect,
};

static const struct draw_backend *g_current = &g_cpu_backend;

void draw_backend_bind_cpu(void (*flush_cb)(int, int, int, int)) {
    g_flush_cb = flush_cb ? flush_cb : cpu_flush_stub;
    g_current = &g_cpu_backend;
}

const struct draw_backend *draw_backend_current(void) { return g_current; }
