#ifndef LIBDRAW_DRAW_H
#define LIBDRAW_DRAW_H

/* libdraw —— 统一 2D 绘制层（对应 Windows 的 Direct2D 层）
 *
 * 设计要点：
 *   - 像素格式统一为 **预乘 ARGB32**（0xAARRGGBB，A 已乘进 RGB）。
 *     src-over 于是退化成  dst = src + dst * (255-a)/255，一步搞定。
 *   - 历史 UI 表面是"直通 RGB"（高 8 位为 0 且实际不透明），
 *     用 draw_target_init_legacy() 包装成 opaque 目标即可：
 *     此时 alpha 恒为 255，公式与老的覆盖混合完全等价，不会改变观感。
 *   - clip 是栈，最多 8 层；所有绘制 API 都遵守 clip。
 *
 * 应用代码不应该再自己写 per-pixel 循环：文字走 draw_text_utf8 / draw_glyph_run，
 * 图片走 draw_image_argb，矩形/线条走 draw_fill_rect / draw_line。
 */

#include <stdint.h>
#include "libtext/text.h"

#define DRAW_MAX_CLIP 8

struct draw_target {
    uint32_t *px;
    int w, h, stride;             /* stride 为像素数 */
    int opaque;                   /* 1 = 直通 RGB 表面（alpha 恒 255） */
    int clip_n;
    int clip[DRAW_MAX_CLIP][4];   /* x0, y0, x1, y1 */
};

/* 目标表面 */
void draw_target_init(struct draw_target *t, uint32_t *px,
                      int w, int h, int stride, int premultiplied);
/* 历史直通表面（不清 alpha，按不透明处理） */
void draw_target_init_legacy(struct draw_target *t, uint32_t *px,
                             int w, int h, int stride);

/* 裁剪栈 */
void draw_push_clip(struct draw_target *t, int x0, int y0, int x1, int y1);
void draw_pop_clip(struct draw_target *t);

/* 颜色工具 */
uint32_t draw_premul(uint32_t argb);          /* 直通 → 预乘 */
static inline uint32_t draw_argb(unsigned a, unsigned r, unsigned g, unsigned b) {
    return ((a & 0xFFu) << 24) | ((r & 0xFFu) << 16) |
           ((g & 0xFFu) << 8) | (b & 0xFFu);
}

/* 历史表面用 0x00RRGGBB，缺省 alpha；迁移时用它补齐 */
static inline uint32_t draw_opaque(uint32_t rgb) {
    return 0xFF000000u | (rgb & 0x00FFFFFFu);
}

/* 单个像素的 src-over（src 必须是预乘） */
void draw_blend_px(uint32_t *dst, uint32_t src);

/* 基本图元（颜色一律直通 ARGB，内部预乘） */
void draw_fill_rect(struct draw_target *t, int x, int y, int w, int h,
                    uint32_t argb);
void draw_fill_round_rect(struct draw_target *t, int x, int y, int w, int h,
                          int radius, uint32_t argb);
void draw_line(struct draw_target *t, int x0, int y0, int x1, int y1,
               int thickness, uint32_t argb);
void draw_frame(struct draw_target *t, int x, int y, int w, int h,
                int thickness, uint32_t argb);

/* 图片：src 为直通 ARGB（0xAARRGGBB），按 alpha 混合 */
void draw_image_argb(struct draw_target *t, int x, int y,
                     const uint32_t *src, int sw, int sh, int sstride);
/* alpha 为整体不透明度（0..255），用于禁用态/淡出 */
void draw_image_argb_alpha(struct draw_target *t, int x, int y,
                           const uint32_t *src, int sw, int sh, int sstride,
                           unsigned alpha);

/* 文字：fg/bg 为直通 ARGB；bg_opaque=1 时先用 bg 填字格 */
int  draw_glyph_run(struct draw_target *t, const struct text_run *run,
                    int x, int y, uint32_t fg, uint32_t bg,
                    int bg_opaque, int lcd);
int  draw_text_utf8(struct draw_target *t, int x, int y, const char *utf8,
               uint16_t ppem, uint32_t fg, uint32_t bg,
               int bg_opaque, int lcd);

/* 兼容：16 行固定单元（8/16 宽）的直通绘制。
 * 历史 UI（mui / wm 标题栏 / desktop_gfx）排版依赖这个单元，
 * 先统一到 libdraw，但暂不改字号与字距，保证观感不变。 */
void draw_cell_glyph(struct draw_target *t, int x, int y, int cw, int ch,
                     const uint8_t *cov, int stride, uint32_t fg, unsigned alpha);
int  draw_text_cells(struct draw_target *t, int x, int y, const char *utf8,
                     uint32_t fg, uint32_t bg, int bg_opaque);

/* 离屏图层：预乘 ARGB 缓冲，最后一次性合成（半透明窗口/浮层用） */
struct draw_layer {
    uint32_t *px;
    int w, h;
};

void draw_layer_begin(struct draw_layer *l, uint32_t *px, int w, int h,
                      struct draw_target *t);
void draw_layer_composite(struct draw_target *t, const struct draw_layer *l,
                          int x, int y, unsigned opacity);

#endif /* LIBDRAW_DRAW_H */
