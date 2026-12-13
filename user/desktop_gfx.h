#ifndef DESKTOP_GFX_H
#define DESKTOP_GFX_H

#include "wm_font.h"
#include "unicode_font.h"
#include "libdraw/draw.h"
#include <stdint.h>

/* gfx_draw_text 的透明背景约定：bit==0 的像素保持原值 */
#define GFX_BG_TRANSPARENT  0xFFFFFFFFu

static unsigned int gfx_lerp(unsigned int a, unsigned int b, int t, int max) {
    if (max <= 0) return a;
    int ar = (a >> 16) & 0xFF, ag = (a >> 8) & 0xFF, ab = a & 0xFF;
    int br = (b >> 16) & 0xFF, bg = (b >> 8) & 0xFF, bb = b & 0xFF;
    int r = ar + (br - ar) * t / max;
    int g = ag + (bg - ag) * t / max;
    int bl = ab + (bb - ab) * t / max;
    return (r << 16) | (g << 8) | bl;
}

/* 文字统一走 libdraw（16 行固定单元，保持历史排版）。
 * bg == GFX_BG_TRANSPARENT 时保留底色，否则先用 bg 填字格。 */
static void gfx_draw_text(unsigned int *pixels, int pw, int ph, int px, int py,
                          const char *s, unsigned int fg, unsigned int bg) {
    struct draw_target t;
    draw_target_init_legacy(&t, pixels, pw, ph, pw);
    if (bg == GFX_BG_TRANSPARENT)
        draw_text_cells(&t, px, py, s, draw_opaque(fg), 0, 0);
    else
        draw_text_cells(&t, px, py, s, draw_opaque(fg), draw_opaque(bg), 1);
}


static void gfx_fill_rect(unsigned int *pixels, int pw, int ph,
                          int x, int y, int w, int h, unsigned int c) {
    for (int j = 0; j < h; j++) {
        int py = y + j;
        if (py < 0 || py >= ph) continue;
        for (int i = 0; i < w; i++) {
            int px = x + i;
            if (px < 0 || px >= pw) continue;
            pixels[py * pw + px] = c;
        }
    }
}
#endif