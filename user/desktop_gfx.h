#ifndef DESKTOP_GFX_H
#define DESKTOP_GFX_H

#include "wm_font.h"
#include "unicode_font.h"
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

static void gfx_draw_text(unsigned int *pixels, int pw, int ph, int px, int py,
                          const char *s, unsigned int fg, unsigned int bg) {
    int transparent = (bg == GFX_BG_TRANSPARENT);
    int fr = (fg >> 16) & 0xFF, fgc = (fg >> 8) & 0xFF, fb = fg & 0xFF;

    const unsigned char *p = (const unsigned char*)s;
    while (*p) {
        uint32_t cp;
        int n = ufont_utf8_decode(p, &cp);
        const uint8_t *g = wm_font_glyph_cov((int)cp);
        int gw = wm_font_width((int)cp);
        if (!g) {
            g = wm_font_glyph_cov('?');
            gw = wm_font_width('?');
        }
        if (!gw) gw = 8;
        for (int r = 0; r < 16; r++) {
            for (int j = 0; j < gw; j++) {
                int x = px + j, y = py + r;
                if (x < 0 || x >= pw || y < 0 || y >= ph) continue;
                int a = g ? g[r * 16 + j] : 0;
                unsigned int *dstp = &pixels[y * pw + x];
                if (!a) {
                    if (!transparent) *dstp = bg;
                } else if (a == 255) {
                    *dstp = fg;
                } else {
                    /* 不透明背景时先按 bg 清字格，再做覆盖混合，
                     * 避免旧文字从抗锯齿边缘透出来。 */
                    unsigned int dst = transparent ? *dstp : bg;
                    int dr = (dst >> 16) & 0xFF, dg = (dst >> 8) & 0xFF;
                    int db = dst & 0xFF;
                    int rr = dr + ((fr - dr) * a >> 8);
                    int gg = dg + ((fgc - dg) * a >> 8);
                    int bb = db + ((fb - db) * a >> 8);
                    *dstp = (rr << 16) | (gg << 8) | bb;
                }
            }
        }
        px += gw;
        p += n;
    }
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