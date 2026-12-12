/* 运行时 TrueType（glyf）字体引擎。
 *
 * 为保持现有 UI 的 16 行位图排版，本引擎把任意 TTF 字形光栅化为：
 *   - 半角（cp < 0x2E80）：8x16，1bpp
 *   - 全角（cp >= 0x2E80）：16x16，1bpp
 * 使用 16.16 定点数与 4x4 超采样，不依赖浮点，适合内核外的用户态库。
 */
#include "ttf_font.h"
#include <string.h>
#include <stdlib.h>

#ifndef TTF_HOST_TEST
#include "syscall.h"
#endif

#define TTF_CACHE_SLOTS     4096
#define TTF_MAX_RAW_POINTS  2048
#define TTF_MAX_EDGES       8192
#define TTF_MAX_CROSSINGS   2048
#define TTF_MAX_DEPTH       8

struct ttf_font {
    const uint8_t *data;
    uint32_t size;
    uint32_t head, maxp, hhea, hmtx, cmap, loca, glyf;
    uint32_t cmap_sub;
    uint16_t upem, num_glyphs, num_hmetrics, loca_format;
    int16_t ascent;
    int loaded;
};

struct ttf_cache_entry {
    uint32_t cp;
    uint8_t  width;
    uint8_t  valid;
    uint8_t  cov[256];   /* 16 行 × 16 像素，8 位覆盖率 */
};

struct ttf_edge {
    int16_t x0, y0, x1, y1;   /* 4 倍超采样坐标 */
};

struct ttf_xf {
    int32_t a, b, c, d;       /* 16.16 矩阵 */
    int32_t e, f;             /* 字体单位平移 */
};

static struct ttf_font g_font;
static struct ttf_cache_entry g_cache[TTF_CACHE_SLOTS];

static int32_t g_raw_x[TTF_MAX_RAW_POINTS];
static int32_t g_raw_y[TTF_MAX_RAW_POINTS];
static uint8_t g_raw_on[TTF_MAX_RAW_POINTS];

static struct ttf_edge g_edges[TTF_MAX_EDGES];
static int g_edge_n;

static int32_t g_cross[TTF_MAX_CROSSINGS];
static int8_t  g_cross_dir[TTF_MAX_CROSSINGS];

static int32_t g_xscale, g_yscale;  /* 16.16 */
static int32_t g_xoff, g_yoff;
static int32_t g_ascent;
static int g_cell_w;

/* ---------------- 基础读取 ---------------- */

static uint16_t rd16(uint32_t off) {
    if (off + 2 > g_font.size) return 0;
    return (uint16_t)((g_font.data[off] << 8) | g_font.data[off + 1]);
}

static int16_t rds16(uint32_t off) {
    return (int16_t)rd16(off);
}

static uint32_t rd32(uint32_t off) {
    if (off + 4 > g_font.size) return 0;
    return ((uint32_t)g_font.data[off] << 24) |
           ((uint32_t)g_font.data[off + 1] << 16) |
           ((uint32_t)g_font.data[off + 2] << 8) |
           g_font.data[off + 3];
}

static uint32_t find_table(uint32_t dir, uint16_t num, const char *tag) {
    for (uint16_t i = 0; i < num; i++) {
        uint32_t e = dir + i * 16;
        if (memcmp(g_font.data + e, tag, 4) == 0)
            return rd32(e + 8);
    }
    return 0;
}

/* ---------------- cmap ---------------- */

static uint32_t find_cmap4(void) {
    uint32_t c = g_font.cmap;
    uint16_t n = rd16(c + 2);
    for (uint16_t i = 0; i < n; i++) {
        uint16_t pid = rd16(c + 4 + i * 8);
        uint32_t sub = c + rd32(c + 8 + i * 8);
        if (rd16(sub) != 4) continue;
        if (pid == 3 || pid == 0) return sub;
    }
    return 0;
}

static uint16_t glyph_index(uint32_t cp) {
    if (cp > 0xFFFF || !g_font.cmap_sub) return 0;
    uint32_t sub = g_font.cmap_sub;
    uint16_t seg2 = rd16(sub + 6);
    int seg = seg2 / 2;
    if (seg <= 0) return 0;

    uint32_t end = sub + 14;
    uint32_t start = end + seg2 + 2;
    uint32_t delta = start + seg2;
    uint32_t range = delta + seg2;

    int lo = 0, hi = seg - 1, idx = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (rd16(end + mid * 2) >= cp) { idx = mid; hi = mid - 1; }
        else lo = mid + 1;
    }
    if (idx < 0) return 0;

    uint16_t sc = rd16(start + idx * 2);
    if (cp < sc) return 0;
    uint16_t d = rd16(delta + idx * 2);
    uint16_t ro = rd16(range + idx * 2);
    if (ro == 0) return (uint16_t)((cp + d) & 0xFFFF);

    uint32_t addr = range + idx * 2u + ro + (cp - sc) * 2u;
    uint16_t g = rd16(addr);
    if (g) g = (uint16_t)((g + d) & 0xFFFF);
    return g;
}

/* ---------------- 轮廓收集 ---------------- */

static void map_point(int32_t x, int32_t y, int32_t *px, int32_t *py) {
    *px = (int32_t)(((int64_t)x * g_xscale) >> 16) + g_xoff;
    *py = (int32_t)(((int64_t)(g_ascent - y) * g_yscale) >> 16) + g_yoff;
}

static void edge_push(int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    if (g_edge_n >= TTF_MAX_EDGES) return;
    if (y0 == y1) return;
    struct ttf_edge *e = &g_edges[g_edge_n++];
    e->x0 = (int16_t)x0; e->y0 = (int16_t)y0;
    e->x1 = (int16_t)x1; e->y1 = (int16_t)y1;
}

/* 字体的三个控制点（字体单位）→ 4x 像素，展平成折线边 */
static void emit_quad(int32_t x0, int32_t y0, int32_t cx, int32_t cy,
                      int32_t x1, int32_t y1) {
    int32_t ax, ay, bx, by, dx, dy, ex, ey;
    map_point(x0, y0, &ax, &ay);
    map_point(cx, cy, &bx, &by);
    map_point(x1, y1, &dx, &dy);
    ax *= 4; ay *= 4; bx *= 4; by *= 4; dx *= 4; dy *= 4;
    (void)ex; (void)ey;

    /* 根据控制点距离选择细分段数 */
    int32_t rough = (bx - ax) + (by - ay) + (bx - dx) + (by - dy);
    if (rough < 0) rough = -rough;
    int segs = 4 + (rough >> 8);
    if (segs > 10) segs = 10;
    if (segs < 3) segs = 3;

    int32_t px = ax, py = ay;
    for (int i = 1; i <= segs; i++) {
        int32_t t = (i * 256) / segs;
        int32_t it = 256 - t;
        int32_t nx = (it * it * ax + 2 * it * t * bx + t * t * dx) >> 16;
        int32_t ny = (it * it * ay + 2 * it * t * by + t * t * dy) >> 16;
        edge_push(px, py, nx, ny);
        px = nx; py = ny;
    }
}

static void emit_line(int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    int32_t ax, ay, bx, by;
    map_point(x0, y0, &ax, &ay);
    map_point(x1, y1, &bx, &by);
    edge_push(ax * 4, ay * 4, bx * 4, by * 4);
}

/* 一个轮廓的点为 g_raw_*[start .. start+count-1]，已变换到字体单位 */
static void flatten_contour(int start, int count) {
    if (count <= 0 || count > TTF_MAX_RAW_POINTS) return;

    int first_on = -1;
    for (int i = 0; i < count; i++) {
        if (g_raw_on[start + i]) { first_on = i; break; }
    }

    int32_t sx, sy;
    if (first_on >= 0) {
        sx = g_raw_x[start + first_on];
        sy = g_raw_y[start + first_on];
    } else {
        sx = (g_raw_x[start + count - 1] + g_raw_x[start]) / 2;
        sy = (g_raw_y[start + count - 1] + g_raw_y[start]) / 2;
    }

    int32_t curx = sx, cury = sy;
    int32_t cx = 0, cy = 0;
    int have_ctrl = 0;

    for (int k = 1; k <= count; k++) {
        int idx = first_on >= 0 ? (first_on + k) % count : k % count;
        int32_t x = g_raw_x[start + idx];
        int32_t y = g_raw_y[start + idx];
        int on = g_raw_on[start + idx];

        if (!on) {
            if (have_ctrl) {
                int32_t mx = (cx + x) / 2;
                int32_t my = (cy + y) / 2;
                emit_quad(curx, cury, cx, cy, mx, my);
                curx = mx; cury = my;
            }
            cx = x; cy = y; have_ctrl = 1;
        } else {
            if (have_ctrl) {
                emit_quad(curx, cury, cx, cy, x, y);
                have_ctrl = 0;
            } else {
                emit_line(curx, cury, x, y);
            }
            curx = x; cury = y;
        }
    }
    /* 闭合 */
    if (have_ctrl) emit_quad(curx, cury, cx, cy, sx, sy);
    else emit_line(curx, cury, sx, sy);
}

static struct ttf_xf xf_identity = { 1 << 16, 0, 0, 1 << 16, 0, 0 };

static void xf_apply(const struct ttf_xf *m, int32_t x, int32_t y,
                     int32_t *ox, int32_t *oy) {
    *ox = (int32_t)(((int64_t)m->a * x + (int64_t)m->c * y) >> 16) + m->e;
    *oy = (int32_t)(((int64_t)m->b * x + (int64_t)m->d * y) >> 16) + m->f;
}

static struct ttf_xf xf_compose(const struct ttf_xf *child,
                                const struct ttf_xf *parent) {
    struct ttf_xf r;
    r.a = (int32_t)(((int64_t)parent->a * child->a +
                     (int64_t)parent->c * child->b) >> 16);
    r.b = (int32_t)(((int64_t)parent->b * child->a +
                     (int64_t)parent->d * child->b) >> 16);
    r.c = (int32_t)(((int64_t)parent->a * child->c +
                     (int64_t)parent->c * child->d) >> 16);
    r.d = (int32_t)(((int64_t)parent->b * child->c +
                     (int64_t)parent->d * child->d) >> 16);
    xf_apply(parent, child->e, child->f, &r.e, &r.f);
    return r;
}

static uint32_t glyph_off(uint16_t gid) {
    if (gid >= g_font.num_glyphs) return 0;
    if (g_font.loca_format == 0)
        return (uint32_t)rd16(g_font.loca + gid * 2) * 2;
    return rd32(g_font.loca + gid * 4);
}

static void emit_glyph(uint16_t gid, const struct ttf_xf *xf, int depth);

static void parse_simple(uint32_t goff, int16_t nc, const struct ttf_xf *xf) {
    if (nc <= 0) return;
    uint32_t endp_base = goff + 10;
    int32_t npoints = (int32_t)rd16(endp_base + (nc - 1) * 2) + 1;
    if (npoints <= 0 || npoints > TTF_MAX_RAW_POINTS) return;

    uint32_t p = endp_base + nc * 2;
    uint16_t ilen = rd16(p);
    p += 2 + ilen;

    static uint8_t flags[TTF_MAX_RAW_POINTS];
    int i = 0;
    while (i < npoints) {
        if (p >= g_font.size) return;
        uint8_t fl = g_font.data[p++];
        int rep = 1;
        if (fl & 0x08) rep += g_font.data[p++];
        while (rep-- > 0 && i < npoints) {
            flags[i] = fl;
            g_raw_on[i] = (fl & 0x01) ? 1 : 0;
            i++;
        }
    }

    int32_t acc = 0;
    for (i = 0; i < npoints; i++) {
        uint8_t fl = flags[i];
        if (fl & 0x02) {
            int32_t d = g_font.data[p++];
            if (!(fl & 0x10)) d = -d;
            acc += d;
        } else if (!(fl & 0x10)) {
            acc += rds16(p); p += 2;
        }
        g_raw_x[i] = acc;
    }
    acc = 0;
    for (i = 0; i < npoints; i++) {
        uint8_t fl = flags[i];
        if (fl & 0x04) {
            int32_t d = g_font.data[p++];
            if (!(fl & 0x20)) d = -d;
            acc += d;
        } else if (!(fl & 0x20)) {
            acc += rds16(p); p += 2;
        }
        g_raw_y[i] = acc;
    }

    for (i = 0; i < npoints; i++) {
        int32_t tx, ty;
        xf_apply(xf, g_raw_x[i], g_raw_y[i], &tx, &ty);
        g_raw_x[i] = tx;
        g_raw_y[i] = ty;
    }

    int start = 0;
    for (int c = 0; c < nc; c++) {
        int end = rd16(endp_base + c * 2);
        int cnt = end - start + 1;
        if (cnt > 0) flatten_contour(start, cnt);
        start = end + 1;
    }
}

static void parse_composite(uint32_t goff, const struct ttf_xf *xf, int depth) {
    uint32_t p = goff + 10;
    int flags;
    do {
        flags = rd16(p); p += 2;
        uint16_t sub = rd16(p); p += 2;

        int32_t dx = 0, dy = 0;
        if (flags & 0x0001) {
            dx = rds16(p); dy = rds16(p + 2); p += 4;
        } else {
            dx = (int8_t)g_font.data[p];
            dy = (int8_t)g_font.data[p + 1];
            p += 2;
        }

        struct ttf_xf comp = xf_identity;
        if (flags & 0x0008) {
            int32_t s = (int32_t)rds16(p) << 2; p += 2;
            comp.a = s; comp.d = s;
        } else if (flags & 0x0040) {
            comp.a = (int32_t)rds16(p) << 2;
            comp.d = (int32_t)rds16(p + 2) << 2;
            p += 4;
        } else if (flags & 0x0080) {
            comp.a = (int32_t)rds16(p) << 2;
            comp.b = (int32_t)rds16(p + 2) << 2;
            comp.c = (int32_t)rds16(p + 4) << 2;
            comp.d = (int32_t)rds16(p + 6) << 2;
            p += 8;
        }

        if (flags & 0x0002) {
            comp.e = dx; comp.f = dy;
        }

        struct ttf_xf combined = xf_compose(&comp, xf);
        emit_glyph(sub, &combined, depth + 1);
    } while (flags & 0x0020);
}

static void emit_glyph(uint16_t gid, const struct ttf_xf *xf, int depth) {
    if (depth > TTF_MAX_DEPTH || gid >= g_font.num_glyphs) return;
    uint32_t off = glyph_off(gid);
    uint32_t off2 = glyph_off((uint16_t)(gid + 1));
    if (off2 <= off) return;

    uint32_t g = g_font.glyf + off;
    int16_t nc = rds16(g);
    if (nc >= 0) parse_simple(g, nc, xf);
    else parse_composite(g, xf, depth);
}

/* ---------------- 光栅化 ---------------- */

static int render_cp(uint32_t cp, uint8_t *cov_out, int *out_width) {
    uint16_t gid = glyph_index(cp);
    if (!gid) return 0;

    int wide = cp >= 0x2E80;
    int cell_w = wide ? 16 : 8;
    memset(cov_out, 0, 256);
    *out_width = cell_w;

    uint32_t off = glyph_off(gid);
    uint32_t off2 = glyph_off((uint16_t)(gid + 1));
    if (off2 <= off) return 1;          /* 空格等无轮廓字形 */

    uint32_t g = g_font.glyf + off;
    int16_t xmin = rds16(g + 2), ymin = rds16(g + 4);
    int16_t xmax = rds16(g + 6), ymax = rds16(g + 8);
    (void)ymin; (void)ymax;
    if (xmax <= xmin) return 1;

    int32_t bbox_w = xmax - xmin;
    if (bbox_w < 1) bbox_w = 1;

    int32_t base = ((wide ? 16 : 14) << 16) / (int32_t)g_font.upem;
    int32_t xscale = base;
    if (((int64_t)bbox_w * xscale >> 16) > cell_w)
        xscale = (int32_t)((cell_w << 16) / bbox_w);

    int32_t yscale = base;
    int32_t inkw = (int32_t)(((int64_t)bbox_w * xscale) >> 16);
    if (inkw > cell_w) inkw = cell_w;
    int32_t xoff = (cell_w - inkw) / 2 -
                   (int32_t)(((int64_t)xmin * xscale) >> 16);

    g_xscale = xscale;
    g_yscale = yscale;
    g_xoff = xoff;
    g_yoff = 0;
    g_ascent = g_font.ascent;
    g_cell_w = cell_w;
    g_edge_n = 0;

    g_raw_on[0] = 1;
    emit_glyph(gid, &xf_identity, 0);

    if (!g_edge_n) return 1;

    /* 4x4 超采样覆盖 */
    uint8_t cov[16][16];
    memset(cov, 0, sizeof(cov));
    int max_x = cell_w * 4;

    for (int sy = 0; sy < 64; sy++) {
        int n = 0;
        for (int i = 0; i < g_edge_n; i++) {
            int32_t y0 = g_edges[i].y0, y1 = g_edges[i].y1;
            if (y0 == y1) continue;
            if ((y0 <= sy && sy < y1) || (y1 <= sy && sy < y0)) {
                int32_t x0 = g_edges[i].x0, x1 = g_edges[i].x1;
                int32_t x = x0 + (sy - y0) * (x1 - x0) / (y1 - y0);
                if (n < TTF_MAX_CROSSINGS) {
                    g_cross[n] = x;
                    g_cross_dir[n] = (y1 > y0) ? 1 : -1;
                    n++;
                }
            }
        }
        if (n < 2) continue;

        /* 按 x 排序（插入排序，单扫描线交点通常很少） */
        for (int i = 1; i < n; i++) {
            int32_t kx = g_cross[i];
            int8_t kd = g_cross_dir[i];
            int j = i - 1;
            while (j >= 0 && g_cross[j] > kx) {
                g_cross[j + 1] = g_cross[j];
                g_cross_dir[j + 1] = g_cross_dir[j];
                j--;
            }
            g_cross[j + 1] = kx;
            g_cross_dir[j + 1] = kd;
        }

        int wind = 0;
        int row = sy >> 2;
        for (int i = 0; i + 1 < n; i++) {
            wind += g_cross_dir[i];
            if (wind == 0) continue;
            int32_t a = g_cross[i], b = g_cross[i + 1];
            if (a < 0) a = 0;
            if (b > max_x) b = max_x;
            for (int32_t x4 = a; x4 < b; x4++)
                cov[row][x4 >> 2]++;
        }
    }

    int bytes_per_row = 16;
    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < cell_w; x++) {
            int n = cov[y][x];             /* 0..16 个 4x 子采样覆盖 */
            /* 近似 sRGB gamma：提高低覆盖率边缘的亮度，
             * 避免小字号抗锯齿后发灰、笔画过细。 */
            int c = 255 - ((16 - n) * (16 - n) * 255 >> 8);
            cov_out[y * bytes_per_row + x] = (uint8_t)c;
        }
    }
    return 1;
}

/* ---------------- 对外接口 ---------------- */

int ttf_load_memory(const uint8_t *data, uint32_t size) {
    if (!data || size < 12) return -1;

    memset(&g_font, 0, sizeof(g_font));
    memset(g_cache, 0, sizeof(g_cache));

    uint32_t base = 0;
    if (memcmp(data, "ttcf", 4) == 0) {
        base = ((uint32_t)data[12] << 24) | ((uint32_t)data[13] << 16) |
               ((uint32_t)data[14] << 8) | data[15];
        if (base + 12 > size) return -1;
    }

    uint32_t sfnt = ((uint32_t)data[base] << 24) | ((uint32_t)data[base + 1] << 16) |
                    ((uint32_t)data[base + 2] << 8) | data[base + 3];
    if (sfnt != 0x00010000 && sfnt != 0x74727565) return -1;

    uint16_t num = (uint16_t)((data[base + 4] << 8) | data[base + 5]);
    if (num == 0 || num > 512) return -1;

    g_font.data = data;
    g_font.size = size;

    uint32_t dir = base + 12;
    g_font.head = find_table(dir, num, "head");
    g_font.maxp = find_table(dir, num, "maxp");
    g_font.hhea = find_table(dir, num, "hhea");
    g_font.hmtx = find_table(dir, num, "hmtx");
    g_font.cmap = find_table(dir, num, "cmap");
    g_font.loca = find_table(dir, num, "loca");
    g_font.glyf = find_table(dir, num, "glyf");
    if (!g_font.head || !g_font.maxp || !g_font.hhea ||
        !g_font.cmap || !g_font.loca || !g_font.glyf)
        return -1;

    g_font.upem = rd16(g_font.head + 18);
    g_font.loca_format = rds16(g_font.head + 50);
    g_font.num_glyphs = rd16(g_font.maxp + 4);
    g_font.ascent = rds16(g_font.hhea + 4);
    g_font.num_hmetrics = rd16(g_font.hhea + 34);
    if (!g_font.upem || !g_font.num_glyphs) return -1;

    g_font.cmap_sub = find_cmap4();
    if (!g_font.cmap_sub) return -1;

    g_font.loaded = 1;
    return 0;
}

int ttf_loaded(void) {
    return g_font.loaded;
}

int ttf_width(uint32_t cp) {
    if (!g_font.loaded || cp > 0xFFFF) return 0;
    if (!glyph_index(cp)) return 0;
    return cp >= 0x2E80 ? 16 : 8;
}

const uint8_t *ttf_glyph_cov(uint32_t cp) {
    if (!g_font.loaded || cp > 0xFFFF) return NULL;

    /* 空格等也需要返回空白字形 */
    if (!glyph_index(cp)) return NULL;

    uint32_t h = (cp * 2654435761u) >> 16;
    struct ttf_cache_entry *e = &g_cache[h & (TTF_CACHE_SLOTS - 1)];
    if (e->valid && e->cp == cp) return e->cov;

    int width = 0;
    uint8_t cov[256];
    memset(cov, 0, sizeof(cov));
    if (!render_cp(cp, cov, &width) || width == 0) return NULL;

    e->cp = cp;
    e->width = (uint8_t)width;
    e->valid = 1;
    memcpy(e->cov, cov, sizeof(cov));
    return e->cov;
}

#ifndef TTF_HOST_TEST
int ttf_load(const char *path) {
    int fd = fs_open(path, FS_O_RDONLY);
    if (fd < 0) return -1;

    struct fstat_buf st;
    if (fs_fstat(fd, &st) < 0 || st.size < 12) {
        fs_close(fd);
        return -1;
    }

    /* 优先用文件映射：页缓存可被多个进程共享，且按需缺页，
     * 比每个进程读入整份 9MB 字体快得多。 */
    uint32_t map_len = (st.size + 0xFFF) & ~0xFFFu;
    unsigned int addr = sys_mmap(0, map_len, PROT_READ,
                                 MAP_PRIVATE | MAP_FILE, fd, 0);
    if ((int)addr > 0) {
        fs_close(fd);
        if (ttf_load_memory((const uint8_t*)addr, st.size) != 0) {
            sys_munmap(addr, map_len);
            return -1;
        }
        return 0;
    }

    /* 回退：整文件读入内存 */
    uint8_t *buf = (uint8_t*)malloc(st.size);
    if (!buf) { fs_close(fd); return -1; }

    uint32_t got = 0;
    while (got < st.size) {
        int n = fs_read(fd, buf + got, st.size - got);
        if (n <= 0) break;
        got += (uint32_t)n;
    }
    fs_close(fd);

    if (got != st.size || ttf_load_memory(buf, st.size) != 0) {
        free(buf);
        return -1;
    }
    return 0;
}
#endif
