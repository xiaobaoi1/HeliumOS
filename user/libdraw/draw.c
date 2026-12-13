/* libdraw/draw.c —— 统一 2D 绘制实现（预乘 ARGB src-over）。 */
#include "libdraw/draw.h"
#include "string.h"

/* ---------------- 目标与裁剪 ---------------- */

void draw_target_init(struct draw_target *t, uint32_t *px,
                      int w, int h, int stride, int premultiplied) {
    if (!t) return;
    memset(t, 0, sizeof(*t));
    t->px = px;
    t->w = w;
    t->h = h;
    t->stride = stride > 0 ? stride : w;
    t->opaque = premultiplied ? 0 : 1;
    t->clip[0][0] = 0;
    t->clip[0][1] = 0;
    t->clip[0][2] = w;
    t->clip[0][3] = h;
    t->clip_n = 1;
}

void draw_target_init_legacy(struct draw_target *t, uint32_t *px,
                             int w, int h, int stride) {
    draw_target_init(t, px, w, h, stride, 0);
}

void draw_push_clip(struct draw_target *t, int x0, int y0, int x1, int y1) {
    if (!t) return;
    if (t->clip_n >= DRAW_MAX_CLIP) return;
    int *prev = t->clip[t->clip_n - 1];
    if (x0 < prev[0]) x0 = prev[0];
    if (y0 < prev[1]) y0 = prev[1];
    if (x1 > prev[2]) x1 = prev[2];
    if (y1 > prev[3]) y1 = prev[3];
    int *c = t->clip[t->clip_n++];
    c[0] = x0; c[1] = y0; c[2] = x1; c[3] = y1;
}

void draw_pop_clip(struct draw_target *t) {
    if (t && t->clip_n > 1) t->clip_n--;
}

/* ---------------- 混合 ---------------- */

uint32_t draw_premul(uint32_t argb) {
    unsigned a = (argb >> 24) & 0xFF;
    if (a == 255) return argb;
    unsigned r = (((argb >> 16) & 0xFF) * a) / 255;
    unsigned g = (((argb >> 8) & 0xFF) * a) / 255;
    unsigned b = ((argb & 0xFF) * a) / 255;
    return (a << 24) | (r << 16) | (g << 8) | b;
}

void draw_blend_px(uint32_t *dst, uint32_t src) {
    unsigned sa = (src >> 24) & 0xFF;
    if (!sa) return;
    if (sa == 255) { *dst = src; return; }

    unsigned d = *dst;
    unsigned da = (d >> 24) & 0xFF;
    unsigned inv = 255 - sa;
    unsigned r = ((src >> 16) & 0xFF) + (((d >> 16) & 0xFF) * inv) / 255;
    unsigned g = ((src >> 8) & 0xFF) + (((d >> 8) & 0xFF) * inv) / 255;
    unsigned b = (src & 0xFF) + ((d & 0xFF) * inv) / 255;
    unsigned a = sa + (da * inv) / 255;
    if (a > 255) a = 255;
    *dst = (a << 24) | (r << 16) | (g << 8) | b;
}

/* ---------------- 图元 ---------------- */

static int clip_rect(struct draw_target *t, int *x, int *y, int *w, int *h) {
    const int *c = t->clip[t->clip_n - 1];
    int x0 = *x, y0 = *y, x1 = *x + *w, y1 = *y + *h;
    if (x0 < c[0]) x0 = c[0];
    if (y0 < c[1]) y0 = c[1];
    if (x1 > c[2]) x1 = c[2];
    if (y1 > c[3]) y1 = c[3];
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > t->w) x1 = t->w;
    if (y1 > t->h) y1 = t->h;
    if (x1 <= x0 || y1 <= y0) return 0;
    *x = x0; *y = y0; *w = x1 - x0; *h = y1 - y0;
    return 1;
}

void draw_fill_rect(struct draw_target *t, int x, int y, int w, int h,
                    uint32_t argb) {
    if (!t || !t->px || w <= 0 || h <= 0) return;
    if (!clip_rect(t, &x, &y, &w, &h)) return;

    uint32_t src = draw_premul(argb);
    unsigned sa = (src >> 24) & 0xFF;
    if (!sa) return;

    if (sa == 255) {
        for (int r = 0; r < h; r++) {
            uint32_t *row = t->px + (size_t)(y + r) * t->stride + x;
            for (int c = 0; c < w; c++) row[c] = src;
        }
        return;
    }
    for (int r = 0; r < h; r++) {
        uint32_t *row = t->px + (size_t)(y + r) * t->stride + x;
        for (int c = 0; c < w; c++) draw_blend_px(&row[c], src);
    }
}

void draw_fill_round_rect(struct draw_target *t, int x, int y, int w, int h,
                          int radius, uint32_t argb) {
    if (radius <= 0 || w <= 2 * radius || h <= 2 * radius) {
        draw_fill_rect(t, x, y, w, h, argb);
        return;
    }
    draw_fill_rect(t, x + radius, y, w - 2 * radius, h, argb);
    draw_fill_rect(t, x, y + radius, radius, h - 2 * radius, argb);
    draw_fill_rect(t, x + w - radius, y + radius, radius, h - 2 * radius, argb);

    for (int j = 0; j < radius; j++) {
        int dy = radius - j - 1;
        /* 整数 sqrt：inset = radius - sqrt(r^2 - dy^2) */
        int sq = 0;
        while ((sq + 1) * (sq + 1) <= radius * radius - dy * dy) sq++;
        int inset = radius - sq;
        if (inset >= radius) continue;
        draw_fill_rect(t, x + inset, y + j, radius - inset, 1, argb);
        draw_fill_rect(t, x + w - radius + inset, y + j, radius - inset, 1, argb);
        draw_fill_rect(t, x + inset, y + h - 1 - j, radius - inset, 1, argb);
        draw_fill_rect(t, x + w - radius + inset, y + h - 1 - j, radius - inset, 1, argb);
    }
}

void draw_frame(struct draw_target *t, int x, int y, int w, int h,
                int thickness, uint32_t argb) {
    if (thickness <= 0) return;
    draw_fill_rect(t, x, y, w, thickness, argb);
    draw_fill_rect(t, x, y + h - thickness, w, thickness, argb);
    draw_fill_rect(t, x, y + thickness, thickness, h - 2 * thickness, argb);
    draw_fill_rect(t, x + w - thickness, y + thickness, thickness,
                   h - 2 * thickness, argb);
}

void draw_line(struct draw_target *t, int x0, int y0, int x1, int y1,
               int thickness, uint32_t argb) {
    if (thickness <= 0) thickness = 1;
    if (x0 == x1) {
        int y = y0 < y1 ? y0 : y1;
        int h = (y0 < y1 ? y1 - y0 : y0 - y1) + 1;
        draw_fill_rect(t, x0 - thickness / 2, y, thickness, h, argb);
        return;
    }
    if (y0 == y1) {
        int x = x0 < x1 ? x0 : x1;
        int w = (x0 < x1 ? x1 - x0 : x0 - x1) + 1;
        draw_fill_rect(t, x, y0 - thickness / 2, w, thickness, argb);
        return;
    }
    /* 一般斜线：DDA，步进对齐 */
    int dx = x1 - x0, dy = y1 - y0;
    int adx = dx < 0 ? -dx : dx;
    int ady = dy < 0 ? -dy : dy;
    int steps = adx > ady ? adx : ady;
    if (steps == 0) { draw_fill_rect(t, x0, y0, thickness, thickness, argb); return; }
    for (int i = 0; i <= steps; i++) {
        /* dx*i、dy*i 的量级在 1e6 以内，32 位就够，别引 64 位除法 */
        int x = x0 + dx * i / steps;
        int y = y0 + dy * i / steps;
        draw_fill_rect(t, x - thickness / 2, y - thickness / 2,
                       thickness, thickness, argb);
    }
}

void draw_image_argb(struct draw_target *t, int x, int y,
                     const uint32_t *src, int sw, int sh, int sstride) {
    draw_image_argb_alpha(t, x, y, src, sw, sh, sstride, 255);
}

void draw_image_argb_alpha(struct draw_target *t, int x, int y,
                           const uint32_t *src, int sw, int sh, int sstride,
                           unsigned alpha) {
    if (!t || !t->px || !src || sw <= 0 || sh <= 0 || !alpha) return;
    int x0 = x, y0 = y, x1 = x + sw, y1 = y + sh;
    if (!clip_rect(t, &x0, &y0, &x1, &y1)) return;

    for (int py = y0; py < y1; py++) {
        const uint32_t *srow = src + (size_t)(py - y) * sstride + (x0 - x);
        uint32_t *drow = t->px + (size_t)py * t->stride + x0;
        for (int px = 0; px < x1 - x0; px++) {
            uint32_t c = srow[px];
            unsigned a = (c >> 24) & 0xFF;
            if (!a) continue;
            if (alpha < 255) a = (a * alpha) / 255;
            uint32_t pm = draw_premul(c);
            /* 按 a 重算预乘（整体不透明度会把 alpha 压低） */
            pm = (a << 24) |
                 ((((pm >> 16) & 0xFF) * a) / 255 << 16) |
                 ((((pm >> 8) & 0xFF) * a) / 255 << 8) |
                 (((pm & 0xFF) * a) / 255);
            draw_blend_px(&drow[px], pm);
        }
    }
}

/* ---------------- 文字 ---------------- */

/* 把覆盖率按 alpha 混合到目标；a 为 0..255，fg 为直通 ARGB。 */
static void blend_cov(struct draw_target *t, int px, int py, unsigned a,
                      uint32_t fg, uint32_t bg, int bg_opaque) {
    if (px < 0 || py < 0 || px >= t->w || py >= t->h) return;
    const int *c = t->clip[t->clip_n - 1];
    if (px < c[0] || py < c[1] || px >= c[2] || py >= c[3]) return;

    uint32_t *dstp = t->px + (size_t)py * t->stride + px;
    if (bg_opaque && !a) { *dstp = draw_premul(bg); return; }
    if (!a) return;

    unsigned fg_a = (fg >> 24) & 0xFF;
    unsigned ea = (a * fg_a) / 255;             /* 有效 alpha */
    if (!ea) return;

    unsigned fr = (fg >> 16) & 0xFF, fb = fg & 0xFF, fgc = (fg >> 8) & 0xFF;
    uint32_t src = (((ea) << 24) | (((fr * ea) / 255) << 16) |
                    (((fgc * ea) / 255) << 8) | ((fb * ea) / 255));
    draw_blend_px(dstp, src);
}

int draw_glyph_run(struct draw_target *t, const struct text_run *run,
                   int x, int y, uint32_t fg, uint32_t bg,
                   int bg_opaque, int lcd) {
    if (!t || !run) return -1;

    uint16_t ppem = run->ppem ? run->ppem : 16;
    int use_lcd = lcd && text_lcd_enabled();

    for (uint32_t i = 0; i < run->count; i++) {
        const struct text_cell *cell = &run->cells[i];
        int pen = x + (int)(cell->x >> 16);

        if (use_lcd) {
            struct text_glyph g[3];
            int ok[3];
            for (int p = 0; p < 3; p++) {
                struct glyph_key k;
                memset(&k, 0, sizeof(k));
                k.face_id = cell->face_id;
                k.cp = cell->cp;
                k.ppem = ppem;
                k.mode = TEXT_MODE_LCD;
                k.phase = (uint8_t)p;
                ok[p] = (text_glyph(&k, &g[p]) == 0);
            }
            if (!ok[0] && !ok[1] && !ok[2]) continue;
            const struct text_glyph *ref = ok[1] ? &g[1] : (ok[0] ? &g[0] : &g[2]);
            int gx = pen + ref->m.bearing_x;
            int gy = y - ref->m.bearing_y;
            for (int r = 0; r < ref->h; r++) {
                for (int c = 0; c < ref->w; c++) {
                    unsigned ar = 0, ag = 0, ab = 0;
                    if (ok[0] && c < g[0].w) ar = g[0].cov[(size_t)r * g[0].stride + c];
                    if (ok[1] && c < g[1].w) ag = g[1].cov[(size_t)r * g[1].stride + c];
                    if (ok[2] && c < g[2].w) ab = g[2].cov[(size_t)r * g[2].stride + c];
                    if (ar == ag && ag == ab) {
                        blend_cov(t, gx + c, gy + r, ag, fg, bg, bg_opaque);
                    } else {
                        /* 通道独立混合 */
                        int px = gx + c, py = gy + r;
                        if (px < 0 || py < 0 || px >= t->w || py >= t->h) continue;
                        const int *cl = t->clip[t->clip_n - 1];
                        if (px < cl[0] || py < cl[1] || px >= cl[2] || py >= cl[3])
                            continue;
                        uint32_t *dstp = t->px + (size_t)py * t->stride + px;
                        unsigned d = bg_opaque ? draw_premul(bg) : *dstp;
                        unsigned dr = (d >> 16) & 0xFF, dg = (d >> 8) & 0xFF;
                        unsigned db = d & 0xFF;
                        unsigned fr = (fg >> 16) & 0xFF, fgc = (fg >> 8) & 0xFF;
                        unsigned fb = fg & 0xFF;
                        unsigned rr = dr + ((fr - dr) * ar >> 8);
                        unsigned gg = dg + ((fgc - dg) * ag >> 8);
                        unsigned bb = db + ((fb - db) * ab >> 8);
                        /* 重建预乘：alpha 取三通道最大 */
                        unsigned a = ar > ag ? (ar > ab ? ar : ab)
                                             : (ag > ab ? ag : ab);
                        *dstp = (a << 24) | (((rr * a) / 255) << 16) |
                                (((gg * a) / 255) << 8) | ((bb * a) / 255);
                    }
                }
            }
        } else {
            struct glyph_key k;
            struct text_glyph g;
            memset(&k, 0, sizeof(k));
            k.face_id = cell->face_id;
            k.cp = cell->cp;
            k.ppem = ppem;
            k.mode = TEXT_MODE_GRAY;
            if (text_glyph(&k, &g) != 0) continue;
            int gx = pen + g.m.bearing_x;
            int gy = y - g.m.bearing_y;
            for (int r = 0; r < g.h; r++) {
                const uint8_t *srow = g.cov + (size_t)r * g.stride;
                for (int c = 0; c < g.w; c++)
                    blend_cov(t, gx + c, gy + r, srow[c], fg, bg, bg_opaque);
            }
        }
    }
    return (int)((run->width + 0xFFFF) >> 16);
}

int draw_text_utf8(struct draw_target *t, int x, int y, const char *utf8,
              uint16_t ppem, uint32_t fg, uint32_t bg,
              int bg_opaque, int lcd) {
    struct text_run run;
    if (text_shape(utf8, ppem, 0, &run) != 0) return -1;
    return draw_glyph_run(t, &run, x, y, fg, bg, bg_opaque, lcd);
}

/* ---------------- 兼容单元文字 ---------------- */

void draw_cell_glyph(struct draw_target *t, int x, int y, int cw, int ch,
                     const uint8_t *cov, int stride, uint32_t fg,
                     unsigned alpha) {
    if (!t || !cov) return;
    if (cw > (int)TEXT_MAX_CELL || ch > (int)TEXT_MAX_CELL) return;
    for (int r = 0; r < ch; r++) {
        const uint8_t *srow = cov + (size_t)r * stride;
        for (int c = 0; c < cw; c++) {
            unsigned a = srow[c];
            if (alpha < 255) a = (a * alpha) / 255;
            blend_cov(t, x + c, y + r, a, fg, 0, 0);
        }
    }
}

int draw_text_cells(struct draw_target *t, int x, int y, const char *utf8,
                    uint32_t fg, uint32_t bg, int bg_opaque) {
    if (!t || !utf8) return -1;
    const unsigned char *p = (const unsigned char *)utf8;
    int start = x;
    uint32_t bgp = draw_premul(bg);

    while (*p) {
        uint32_t cp;
        int n = text_utf8_decode(p, &cp);
        if (n <= 0) break;

        struct text_glyph g;
        if (text_legacy_glyph(cp, &g) != 0) { p += n; continue; }

        int cw = g.w;
        if (bg_opaque) draw_fill_rect(t, x, y, cw, g.h, bgp);
        draw_cell_glyph(t, x, y, cw, g.h, g.cov, g.stride, fg, 255);
        x += cw;
        p += n;
    }
    return x - start;
}

/* ---------------- 图层 ---------------- */

void draw_layer_begin(struct draw_layer *l, uint32_t *px, int w, int h,
                      struct draw_target *t) {
    (void)t;
    if (!l) return;
    l->px = px;
    l->w = w;
    l->h = h;
    if (px && w > 0 && h > 0)
        memset(px, 0, (size_t)w * (size_t)h * sizeof(uint32_t));
}

void draw_layer_composite(struct draw_target *t, const struct draw_layer *l,
                          int x, int y, unsigned opacity) {
    if (!t || !l || !l->px) return;
    if (opacity > 255) opacity = 255;
    if (!opacity) return;

    for (int r = 0; r < l->h; r++) {
        int py = y + r;
        if (py < 0 || py >= t->h) continue;
        for (int c = 0; c < l->w; c++) {
            int px = x + c;
            if (px < 0 || px >= t->w) continue;
            const int *cl = t->clip[t->clip_n - 1];
            if (px < cl[0] || py < cl[1] || px >= cl[2] || py >= cl[3]) continue;

            uint32_t s = l->px[(size_t)r * l->w + c];
            unsigned a = (s >> 24) & 0xFF;
            if (!a) continue;
            if (opacity < 255) {
                a = (a * opacity) / 255;
                s = (a << 24) |
                    ((((s >> 16) & 0xFF) * a) / 255 << 16) |
                    ((((s >> 8) & 0xFF) * a) / 255 << 8) |
                    (((s & 0xFF) * a) / 255);
                if (!a) continue;
            }
            draw_blend_px(&t->px[(size_t)py * t->stride + px], s);
        }
    }
}
