#include "methylui/mui_surface.h"
#include "methylui/mui_font.h"
#include "unicode_font.h"
#include "libdraw/draw.h"

static void put_pixel(struct mui_surface *s, int x, int y, unsigned int rgb) {
    if (x < 0 || y < 0 || x >= s->w || y >= s->h) return;
    if (s->clip_on) {
        if (x < s->clip_x0 || y < s->clip_y0 ||
            x >= s->clip_x1 || y >= s->clip_y1) return;
    }
    s->pixels[y * s->w + x] = rgb;
}

void mui_mark_dirty(struct mui_surface *s,
                    int x0, int y0, int x1, int y1) {
    if (!s || !s->hdr) return;
    if (x1 <= x0 || y1 <= y0) return;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > s->w) x1 = s->w;
    if (y1 > s->h) y1 = s->h;
    if (s->clip_on) {
        if (x0 < s->clip_x0) x0 = s->clip_x0;
        if (y0 < s->clip_y0) y0 = s->clip_y0;
        if (x1 > s->clip_x1) x1 = s->clip_x1;
        if (y1 > s->clip_y1) y1 = s->clip_y1;
    }
    if (x1 <= x0 || y1 <= y0) return;

    uint32_t ux0 = (uint32_t)x0, uy0 = (uint32_t)y0;
    uint32_t ux1 = (uint32_t)x1, uy1 = (uint32_t)y1;

    if (s->hdr->cur_x1 <= s->hdr->cur_x0 ||
        s->hdr->cur_x0 == SHM_DIRTY_EMPTY) {
        s->hdr->cur_x0 = ux0; s->hdr->cur_y0 = uy0;
        s->hdr->cur_x1 = ux1; s->hdr->cur_y1 = uy1;
    } else {
        if (ux0 < s->hdr->cur_x0) s->hdr->cur_x0 = ux0;
        if (uy0 < s->hdr->cur_y0) s->hdr->cur_y0 = uy0;
        if (ux1 > s->hdr->cur_x1) s->hdr->cur_x1 = ux1;
        if (uy1 > s->hdr->cur_y1) s->hdr->cur_y1 = uy1;
    }
}

void mui_fill(struct mui_surface *s, int x, int y, int w, int h,
              unsigned int rgb) {
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            put_pixel(s, x + i, y + j, rgb);
    mui_mark_dirty(s, x, y, x + w, y + h);
}

void mui_border(struct mui_surface *s, int x, int y, int w, int h,
                unsigned int rgb) {
    if (w <= 0 || h <= 0) return;
    mui_fill(s, x, y, w, 1, rgb);
    mui_fill(s, x, y + h - 1, w, 1, rgb);
    mui_fill(s, x, y, 1, h, rgb);
    mui_fill(s, x + w - 1, y, 1, h, rgb);
}

int mui_draw_char(struct mui_surface *s, int x, int y, unsigned int cp,
                  unsigned int fg, unsigned int bg) {
    int cov_stride = 16, gw = 0, gh = 0;
    const uint8_t *g = ufont_glyph_cell(cp, &cov_stride, &gw, &gh);
    int w = gw ? gw : mui_font_width((int)cp);
    if (!w) w = MUI_FONT_W;

    /* 统一走 libdraw：直通 RGB 表面按 opaque 目标包装，像素结果与手写循环一致 */
    struct draw_target t;
    draw_target_init_legacy(&t, s->pixels, s->w, s->h, s->w);
    if (s->clip_on)
        draw_push_clip(&t, s->clip_x0, s->clip_y0, s->clip_x1, s->clip_y1);

    draw_fill_rect(&t, x, y, w, MUI_FONT_H, draw_opaque(bg));
    if (g) {
        int chh = (gh > 0 && gh < MUI_FONT_H) ? gh : MUI_FONT_H;
        draw_cell_glyph(&t, x, y, gw, chh, g, cov_stride, draw_opaque(fg), 255);
    }
    return w;
}

int mui_text(struct mui_surface *s, int x, int y, const char *str,
             unsigned int fg, unsigned int bg) {
    int start_x = x;
    const unsigned char *p = (const unsigned char*)str;
    while (*p) {
        uint32_t cp;
        int n = ufont_utf8_decode(p, &cp);
        x += mui_draw_char(s, x, y, cp, fg, bg);
        p += n;
    }
    return x - start_x;
}

int mui_text_width(const char *str) {
    int w = 0;
    const unsigned char *p = (const unsigned char*)str;
    while (*p) {
        uint32_t cp;
        int n = ufont_utf8_decode(p, &cp);
        int cw = mui_font_width((int)cp);
        w += cw ? cw : MUI_FONT_W;
        p += n;
    }
    return w;
}

