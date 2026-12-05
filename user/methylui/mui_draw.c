#include "methylui/mui_draw.h"
#include "methylui/mui_theme.h"
#include "methylui/mui_font.h"
#include "unicode_font.h"
#include <stdint.h>

unsigned int mui_blend(unsigned int a, unsigned int b, int t, int max) {
    if (max <= 0) return a;
    if (t < 0) t = 0;
    if (t > max) t = max;
    int ar = (a >> 16) & 0xFF, ag = (a >> 8) & 0xFF, ab = a & 0xFF;
    int br = (b >> 16) & 0xFF, bg = (b >> 8) & 0xFF, bb = b & 0xFF;
    int r = ar + (br - ar) * t / max;
    int g = ag + (bg - ag) * t / max;
    int bl = ab + (bb - ab) * t / max;
    return ((unsigned)r << 16) | ((unsigned)g << 8) | (unsigned)bl;
}

void mui_draw_rrect(struct mui_surface *s, int x, int y, int w, int h,
                    int r, unsigned int rgb) {
    if (w <= 0 || h <= 0) return;
    if (r < 1) { mui_fill(s, x, y, w, h, rgb); return; }
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    for (int j = 0; j < h; j++) {
        int inset = 0;
        int dy = 0;
        if (j < r) dy = r - j;
        else if (j >= h - r) dy = j - (h - r) + 1;
        if (dy) {
            while (inset < r &&
                   (r - inset) * (r - inset) + dy * dy > r * r)
                inset++;
        }
        mui_fill(s, x + inset, y + j, w - 2 * inset, 1, rgb);
    }
}

void mui_draw_rframe(struct mui_surface *s, int x, int y, int w, int h,
                     int r, unsigned int stroke, unsigned int fill) {
    mui_draw_rrect(s, x, y, w, h, r, stroke);
    if (fill != stroke)
        mui_draw_rrect(s, x + 1, y + 1, w - 2, h - 2,
                       r > 1 ? r - 1 : 0, fill);
}

void mui_draw_shadow(struct mui_surface *s, int x, int y, int w, int h,
                     int r, int spread) {
    if (spread <= 0) return;
    for (int i = spread; i >= 1; i--) {
        unsigned int c = mui_blend(MUI3_COL_BG, 0x000000, i * 18, spread * 100);
        if (i > 2) c = mui_blend(MUI3_COL_BG, 0x000000, 25, 100);
        mui_draw_rrect(s, x - i, y - i + 2, w + i * 2, h + i * 2, r + i, c);
    }
}

void mui_draw_line(struct mui_surface *s, int x0, int y0, int x1, int y1,
                   unsigned int rgb) {
    int dx = x1 >= x0 ? x1 - x0 : x0 - x1;
    int sx = x0 < x1 ? 1 : -1;
    int dy = y1 >= y0 ? -(y1 - y0) : -(y0 - y1);
    int sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        mui_fill(s, x0, y0, 1, 1, rgb);
        if (x0 == x1 && y0 == y1) break;
        int e2 = err * 2;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

void mui_draw_circle(struct mui_surface *s, int cx, int cy, int r,
                     unsigned int rgb) {
    for (int dy = -r; dy <= r; dy++)
        for (int dx = -r; dx <= r; dx++)
            if (dx * dx + dy * dy <= r * r)
                mui_fill(s, cx + dx, cy + dy, 1, 1, rgb);
}

void mui_draw_ring(struct mui_surface *s, int cx, int cy, int ro, int th,
                   unsigned int rgb) {
    int ri = ro - th;
    if (ri < 0) ri = 0;
    for (int dy = -ro; dy <= ro; dy++)
        for (int dx = -ro; dx <= ro; dx++) {
            int d = dx * dx + dy * dy;
            if (d <= ro * ro && d >= ri * ri)
                mui_fill(s, cx + dx, cy + dy, 1, 1, rgb);
        }
}

int mui_draw_text_clip(struct mui_surface *s, int x, int y, int max_w,
                       const char *str, unsigned int fg, unsigned int bg) {
    if (max_w <= 0) return 0;
    mui_fill(s, x, y, max_w, MUI_FONT_H, bg);
    int used = 0;
    const unsigned char *p = (const unsigned char *)str;
    while (*p) {
        uint32_t cp;
        int n = ufont_utf8_decode(p, &cp);
        int cw = mui_font_width((int)cp);
        if (!cw) cw = MUI_FONT_W;
        if (used + cw > max_w) break;
        mui_draw_char(s, x + used, y, cp, fg, bg);
        used += cw;
        p += n;
    }
    return used;
}

int mui_draw_text_2x(struct mui_surface *s, int x, int y, const char *str,
                     unsigned int fg, unsigned int bg) {
    int start = x;
    const unsigned char *p = (const unsigned char *)str;
    while (*p) {
        uint32_t cp;
        int n = ufont_utf8_decode(p, &cp);
        const uint8_t *g = mui_font_glyph((int)cp);
        int gw = mui_font_width((int)cp);
        if (!gw) gw = MUI_FONT_W;
        mui_fill(s, x, y, gw * 2, MUI_FONT_H * 2, bg);
        if (g) {
            for (int r = 0; r < MUI_FONT_H; r++)
                for (int j = 0; j < gw; j++) {
                    int bit = gw == 16
                        ? (g[r * 2 + (j >> 3)] & (0x80 >> (j & 7)))
                        : (g[r] & (0x80 >> j));
                    if (bit)
                        mui_fill(s, x + j * 2, y + r * 2, 2, 2, fg);
                }
        }
        x += gw * 2;
        p += n;
    }
    return x - start;
}

/* ---------------- 图标 ---------------- */

static void ipx(struct mui_surface *s, int x, int y, int w, int h,
                int k, unsigned int c) {
    mui_fill(s, x * k, y * k, w * k, h * k, c);
}

static void iline(struct mui_surface *s, int x0, int y0, int x1, int y1,
                  int k, unsigned int c) {
    int dx = x1 >= x0 ? x1 - x0 : x0 - x1;
    int sx = x0 < x1 ? 1 : -1;
    int dy = y1 >= y0 ? y1 - y0 : y0 - y1;
    int sy = y0 < y1 ? 1 : -1;
    int err = dx - dy;
    for (;;) {
        ipx(s, x0, y0, 1, 1, k, c);
        if (x0 == x1 && y0 == y1) break;
        int e2 = err * 2;
        if (e2 > -dy) { err -= dy; x0 += sx; }
        if (e2 < dx) { err += dx; y0 += sy; }
    }
}

static void icircle(struct mui_surface *s, int cx, int cy, int r,
                    int k, unsigned int c) {
    for (int dy = -r; dy <= r; dy++)
        for (int dx = -r; dx <= r; dx++)
            if (dx * dx + dy * dy <= r * r)
                ipx(s, cx + dx, cy + dy, 1, 1, k, c);
}

static void iring(struct mui_surface *s, int cx, int cy, int ro, int th,
                  int k, unsigned int c) {
    int ri = ro - th;
    if (ri < 1) ri = 1;
    for (int dy = -ro; dy <= ro; dy++)
        for (int dx = -ro; dx <= ro; dx++) {
            int d = dx * dx + dy * dy;
            if (d <= ro * ro && d >= ri * ri)
                ipx(s, cx + dx, cy + dy, 1, 1, k, c);
        }
}

/* 以 (cx,cy) 为圆心、只画上半部分的弧。 */
static void iarc(struct mui_surface *s, int cx, int cy, int ro, int th,
                 int k, unsigned int c) {
    int ri = ro - th;
    if (ri < 1) ri = 1;
    for (int dy = -ro; dy <= 0; dy++)
        for (int dx = -ro; dx <= ro; dx++) {
            int d = dx * dx + dy * dy;
            if (d <= ro * ro && d >= ri * ri &&
                (dx >= 0 ? dx : -dx) <= (-dy) * 2 + 1)
                ipx(s, cx + dx, cy + dy, 1, 1, k, c);
        }
}

void mui_draw_icon(struct mui_surface *s, int x, int y, int size,
                   unsigned int rgb, int icon) {
    if (!s || icon <= 0) return;
    int k = size >= 24 ? 1 : 1;
    if (size >= 20) k = 1;
    /* 所有图标在 16×16 网格绘制；通过偏移居中到 size。 */
    int ox = x + (size - 16) / 2;
    int oy = y + (size - 16) / 2;
    x = ox; y = oy;

#define IP(a,b,cw,ch) ipx(s, x+(a), y+(b), cw, ch, 1, rgb)
#define IL(a,b,c,d)   iline(s, x+(a), y+(b), x+(c), y+(d), 1, rgb)
#define IC(cx,cy,r)   icircle(s, x+(cx), y+(cy), r, 1, rgb)
#define IR(cx,cy,ro,th) iring(s, x+(cx), y+(cy), ro, th, 1, rgb)
#define IA(cx,cy,ro,th) iarc(s, x+(cx), y+(cy), ro, th, 1, rgb)

    switch (icon) {
    case MUI_ICON_CHEVRON_DOWN:
        IL(4, 6, 8, 10); IL(8, 10, 12, 6); break;
    case MUI_ICON_CHEVRON_RIGHT:
        IL(6, 4, 10, 8); IL(10, 8, 6, 12); break;
    case MUI_ICON_CHEVRON_LEFT:
        IL(10, 4, 6, 8); IL(6, 8, 10, 12); break;
    case MUI_ICON_CHEVRON_UP:
        IL(4, 10, 8, 6); IL(8, 6, 12, 10); break;
    case MUI_ICON_CHECK:
        IL(3, 8, 6, 12); IL(6, 12, 13, 4); break;
    case MUI_ICON_CLOSE:
        IL(4, 4, 12, 12); IL(12, 4, 4, 12); break;
    case MUI_ICON_MINIMIZE:
        IP(3, 8, 10, 1); break;
    case MUI_ICON_MAXIMIZE:
        IP(3, 3, 10, 1); IP(3, 12, 10, 1);
        IP(3, 3, 1, 10); IP(12, 3, 1, 10); break;
    case MUI_ICON_RESTORE:
        IP(3, 5, 8, 1); IP(3, 5, 1, 8); IP(10, 5, 1, 8);
        IP(3, 12, 8, 1); IP(7, 2, 6, 1); IP(12, 2, 1, 7); break;
    case MUI_ICON_WIFI:
        IA(8, 13, 5, 2); IA(8, 13, 8, 2); IA(8, 13, 11, 2);
        IC(8, 13, 1); break;
    case MUI_ICON_WIFI_OFF:
        IA(8, 13, 5, 2); IA(8, 13, 8, 2); IC(8, 13, 1);
        IL(3, 3, 13, 13); break;
    case MUI_ICON_LOCK:
        mui_draw_rrect(s, x + 3, y + 7, 10, 8, 2, rgb);
        IR(8, 7, 4, 2);
        for (int dy = -4; dy <= 0; dy++)
            for (int dx = -4; dx <= 4; dx++) {
                int d = dx * dx + dy * dy;
                if (d <= 16 && d >= 4 && dy <= 0)
                    ipx(s, x + 8 + dx, y + 7 + dy, 1, 1, 1, rgb);
            }
        ipx(s, x + 7, y + 11, 2, 3, 1, MUI3_COL_CARD);
        break;
    case MUI_ICON_SETTINGS:
        IR(8, 8, 4, 2);
        IP(7, 1, 2, 3); IP(7, 12, 2, 3);
        IP(1, 7, 3, 2); IP(12, 7, 3, 2);
        IP(3, 3, 2, 2); IP(11, 3, 2, 2);
        IP(3, 11, 2, 2); IP(11, 11, 2, 2);
        break;
    case MUI_ICON_SEARCH:
        IR(7, 7, 4, 1); IL(10, 10, 14, 14); break;
    case MUI_ICON_ADD:
        IL(8, 3, 8, 13); IL(3, 8, 13, 8); break;
    case MUI_ICON_PERSON:
        IC(8, 5, 3);
        for (int dy = 0; dy <= 5; dy++)
            for (int dx = -6; dx <= 6; dx++)
                if (dx * dx + dy * dy <= 36)
                    ipx(s, x + 8 + dx, y + 10 + dy, 1, 1, 1, rgb);
        break;
    case MUI_ICON_INFO:
        IR(8, 8, 7, 1);
        IP(7, 4, 2, 2); IP(7, 7, 2, 5);
        break;
    case MUI_ICON_WARNING:
        IL(8, 3, 15, 13); IL(15, 13, 1, 13); IL(1, 13, 8, 3);
        IP(7, 6, 2, 4); IP(7, 11, 2, 2);
        break;
    case MUI_ICON_ERROR:
        IR(8, 8, 7, 1);
        IL(5, 5, 11, 11); IL(11, 5, 5, 11);
        break;
    case MUI_ICON_SUCCESS:
        IR(8, 8, 7, 1);
        IL(4, 8, 7, 11); IL(7, 11, 12, 5);
        break;
    case MUI_ICON_MENU:
        IP(2, 4, 12, 1); IP(2, 8, 12, 1); IP(2, 12, 12, 1); break;
    case MUI_ICON_MORE:
        IC(3, 8, 1); IC(8, 8, 1); IC(13, 8, 1); break;
    case MUI_ICON_PLAY:
        IL(4, 3, 13, 8); IL(13, 8, 4, 13); IL(4, 13, 4, 3); break;
    case MUI_ICON_REFRESH:
        IA(8, 8, 6, 2);
        IL(12, 2, 14, 5); IL(14, 5, 11, 5);
        IL(4, 14, 2, 11); IL(2, 11, 5, 11);
        break;
    case MUI_ICON_DELETE:
        IP(3, 3, 10, 1); IP(6, 1, 4, 1);
        IP(4, 5, 8, 1); IP(4, 5, 1, 8); IP(11, 5, 1, 8);
        IP(4, 12, 8, 1); IP(6, 7, 1, 4); IP(9, 7, 1, 4); break;
    case MUI_ICON_FOLDER:
        IP(2, 4, 5, 2); IP(2, 5, 12, 9);
        IP(4, 7, 8, 1); break;
    case MUI_ICON_FILE:
        IP(4, 2, 8, 12); IP(10, 2, 2, 2); IP(12, 4, 1, 2);
        IP(6, 6, 4, 1); IP(6, 9, 4, 1); break;
    case MUI_ICON_DISK:
        mui_draw_rrect(s, x + 2, y + 3, 12, 10, 2, rgb);
        ipx(s, x + 5, y + 5, 6, 3, 1, MUI3_COL_CARD);
        ipx(s, x + 5, y + 10, 6, 1, 1, MUI3_COL_CARD);
        break;
    case MUI_ICON_GLOBE:
        IR(8, 8, 7, 1);
        IP(8, 2, 1, 13); IP(2, 8, 13, 1);
        IL(4, 4, 10, 4); IL(4, 12, 10, 12); break;
    case MUI_ICON_DOWNLOAD:
        IL(8, 2, 8, 11); IL(4, 7, 8, 11); IL(12, 7, 8, 11);
        IP(3, 13, 10, 1); break;
    case MUI_ICON_UPLOAD:
        IL(8, 12, 8, 3); IL(4, 7, 8, 3); IL(12, 7, 8, 3);
        IP(3, 13, 10, 1); break;
    case MUI_ICON_EYE:
        IL(1, 8, 8, 3); IL(8, 3, 15, 8); IL(15, 8, 8, 13);
        IL(8, 13, 1, 8); IC(8, 8, 2); break;
    case MUI_ICON_EYE_OFF:
        IL(1, 8, 8, 3); IL(15, 8, 8, 13);
        IL(8, 13, 1, 8); IC(8, 8, 2); IL(3, 14, 13, 2); break;
    case MUI_ICON_VOLUME:
        IP(2, 6, 4, 4); IP(5, 4, 2, 8); IP(7, 3, 1, 10);
        for (int i = 0; i < 2; i++) {
            int r = 3 + i * 3;
            for (int dy = -r; dy <= 0; dy++)
                for (int dx = 0; dx <= r; dx++) {
                    int d = dx * dx + dy * dy;
                    if (d <= r * r && d >= (r - 1) * (r - 1) && dx >= 0)
                        ipx(s, x + 9 + dx, y + 8 + dy, 1, 1, 1, rgb);
                }
        }
        break;
    case MUI_ICON_BLUETOOTH:
        IL(8, 2, 8, 14); IL(8, 2, 12, 5); IL(12, 5, 4, 11);
        IL(4, 5, 12, 11); IL(12, 11, 8, 14); break;
    case MUI_ICON_STAR:
        IL(8, 2, 10, 6); IL(10, 6, 14, 7); IL(14, 7, 11, 10);
        IL(11, 10, 12, 14); IL(12, 14, 8, 12); IL(8, 12, 4, 14);
        IL(4, 14, 5, 10); IL(5, 10, 2, 7); IL(2, 7, 6, 6);
        IL(6, 6, 8, 2); break;
    case MUI_ICON_HEART:
        IC(5, 6, 3); IC(11, 6, 3);
        IL(2, 7, 8, 13); IL(14, 7, 8, 13);
        IP(4, 8, 8, 5); break;
    case MUI_ICON_EDIT:
        IL(2, 13, 11, 4); IL(4, 14, 13, 5); IL(11, 4, 13, 6);
        IL(13, 5, 14, 2); IP(2, 13, 3, 1); break;
    case MUI_ICON_COPY:
        IP(2, 5, 8, 1); IP(2, 5, 1, 9); IP(2, 13, 8, 1);
        IP(9, 5, 1, 3); IP(6, 2, 8, 1); IP(13, 2, 1, 9);
        IP(6, 11, 8, 1); IP(6, 2, 1, 2); break;
    case MUI_ICON_HOME:
        IL(2, 8, 8, 2); IL(8, 2, 14, 8);
        IP(4, 8, 1, 7); IP(11, 8, 1, 7); IP(4, 14, 8, 1);
        IP(7, 10, 2, 4); break;
    case MUI_ICON_BATTERY:
        IP(2, 5, 11, 7); IP(3, 6, 9, 5);
        IP(13, 7, 1, 3); IP(4, 7, 3, 3); break;
    default:
        IC(8, 8, 3);
        break;
    }
#undef IP
#undef IL
#undef IC
#undef IR
#undef IA
}
