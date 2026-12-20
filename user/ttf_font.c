/* 运行时 TrueType（glyf）内核：解析 + 轮廓展平 + 扫描线光栅化。
 *
 * 本文件不含缓存、不含回退。字形缓存键（face/cp/ppem/mode/phase）、回退链、
 * 排版都在 libtext/font.c；这里只提供"给我一个字符和 ppem，返回覆盖率位图"。
 *
 * 两种输出形态：
 *   LEGACY —— 16 行固定单元（半角 8 宽、全角 16 宽），墨迹居中。历史 UI 依赖
 *             这一形态（mui/wm/desktop_gfx 都按 16 行、stride 16 取用），
 *             所以曲线与缩放参数保持不变，保证升级前后像素一致。
 *   GRAY/LCD —— 按 ppem 渲染，宽度取墨迹、基线在 ascent 处，配合 hmtx advance。
 *
 * 全部 16.16 定点 + 4x4 超采样，不依赖浮点，可在用户态 freestanding 环境运行。
 */
#include "ttf_font.h"
#include "libtext/text.h"
#include <string.h>
#include <stdlib.h>

#ifndef TTF_HOST_TEST
#include "syscall.h"
#endif

#define TTF_MAX_RAW_POINTS  2048
#define TTF_MAX_EDGES       8192
#define TTF_MAX_CROSSINGS   2048
#define TTF_MAX_DEPTH       8

struct ttf_font {
    const uint8_t *data;
    uint32_t size;
    uint32_t head, maxp, hhea, hmtx, cmap, loca, glyf, kern;
    uint32_t cmap_sub;
    uint32_t kern_pairs;      /* format 0 二元组数组偏移 */
    uint16_t kern_npairs;
    uint16_t upem, num_glyphs, num_hmetrics, loca_format;
    int16_t ascent, descent;
    int loaded;
};

struct ttf_edge {
    int16_t x0, y0, x1, y1;   /* 4 倍超采样坐标 */
};

struct ttf_xf {
    int32_t a, b, c, d;       /* 16.16 矩阵 */
    int32_t e, f;             /* 字体单位平移 */
};

static struct ttf_font g_font;

static int32_t g_raw_x[TTF_MAX_RAW_POINTS];
static int32_t g_raw_y[TTF_MAX_RAW_POINTS];
static uint8_t g_raw_on[TTF_MAX_RAW_POINTS];

static struct ttf_edge g_edges[TTF_MAX_EDGES];
static int g_edge_n;

static int32_t g_cross[TTF_MAX_CROSSINGS];
static int8_t  g_cross_dir[TTF_MAX_CROSSINGS];

/* 覆盖计数（每像素 0..16 个 4x4 子采样），只在本文件的渲染入口内使用 */
static uint8_t g_cov_cnt[TEXT_MAX_CELL][TEXT_MAX_CELL + 2];

static int32_t g_xscale, g_yscale;  /* 16.16 */
static int32_t g_xoff, g_yoff;
static int g_xshift4;               /* 子像素水平偏移（1/4 像素） */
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
    e->x0 = (int16_t)(x0 + g_xshift4); e->y0 = (int16_t)y0;
    e->x1 = (int16_t)(x1 + g_xshift4); e->y1 = (int16_t)y1;
}

/* 字体的三个控制点（字体单位）→ 4x 像素，展平成折线边 */
static void emit_quad(int32_t x0, int32_t y0, int32_t cx, int32_t cy,
                      int32_t x1, int32_t y1) {
    int32_t ax, ay, bx, by, dx, dy;
    map_point(x0, y0, &ax, &ay);
    map_point(cx, cy, &bx, &by);
    map_point(x1, y1, &dx, &dy);
    ax *= 4; ay *= 4; bx *= 4; by *= 4; dx *= 4; dy *= 4;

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
    if (start < 0 || start >= TTF_MAX_RAW_POINTS ||
        count <= 0 || count > TTF_MAX_RAW_POINTS - start) return;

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

/* ---------------- hmtx / kern / 度量 ---------------- */

static uint16_t hmtx_units(uint16_t gid) {
    if (!g_font.hmtx || g_font.num_hmetrics == 0) return 0;
    uint16_t i = (gid < g_font.num_hmetrics) ? gid
                                             : (uint16_t)(g_font.num_hmetrics - 1);
    return rd16(g_font.hmtx + i * 4);
}

int ttf_upem(void) { return g_font.loaded ? g_font.upem : 0; }

/* ---------------- 32 位定点乘除 ----------------
 * 用户态程序由 ld 直接链接、不挂 libgcc，所以这里不能出现 64 位除法
 * （会拉进 __divdi3）。下面用 32 位长除拼出 (a*b/c) 的 16.16 结果，
 * 前提：|a| < 2^16、|b| <= 1024、c > 0 —— ttf 的 units/ppem/upem 都满足。
 */
static int32_t fixed_frac16(int32_t r, int32_t c) {
    int32_t out = 0;
    for (int i = 0; i < 16; i++) {
        r <<= 1;                 /* r < c <= 65535，左移后仍装得下 */
        out <<= 1;
        if (r >= c) { r -= c; out |= 1; }
    }
    return out;
}

static int32_t fixed_muldiv16(int32_t a, int32_t b, int32_t c) {
    if (c <= 0 || !a || !b) return 0;
    int neg = 0;
    if (a < 0) { a = -a; neg = !neg; }
    if (b < 0) { b = -b; neg = !neg; }

    int32_t prod = a * b;               /* <= 25e6，int32 装得下 */
    int32_t q = prod / c;
    int32_t frac = fixed_frac16(prod % c, c);
    if (q > 32767) q = 32767;           /* 现实中不会发生，防移位溢出 */
    int32_t v = (q << 16) + frac;
    return neg ? -v : v;
}

int ttf_ascent_px(uint16_t ppem) {
    if (!g_font.loaded || !g_font.upem) return 0;
    int v = ((int)g_font.ascent * (int)ppem) / (int)g_font.upem;
    return v > 0 ? v : 0;
}

int ttf_descent_px(uint16_t ppem) {
    if (!g_font.loaded || !g_font.upem) return 0;
    int d = -(int)g_font.descent;
    if (d < 0) d = 0;
    return (d * (int)ppem) / (int)g_font.upem;
}

int32_t ttf_advance_16_16(uint32_t cp, uint16_t ppem) {
    if (!g_font.loaded || !g_font.upem || ppem == 0) return 0;
    uint16_t gid = glyph_index(cp);
    if (!gid) return 0;
    int32_t units = (int32_t)hmtx_units(gid);
    if (units <= 0) units = (int32_t)(g_font.upem / 2);   /* 无 hmtx：半角兜底 */
    return fixed_muldiv16(units, (int32_t)ppem, (int32_t)g_font.upem);
}

int32_t ttf_kern_16_16(uint32_t left_cp, uint32_t right_cp, uint16_t ppem) {
    if (!g_font.loaded || !g_font.kern || !g_font.kern_pairs || ppem == 0)
        return 0;
    uint16_t a = glyph_index(left_cp);
    uint16_t b = glyph_index(right_cp);
    if (!a || !b) return 0;

    uint32_t base = g_font.kern_pairs;
    int lo = 0, hi = (int)g_font.kern_npairs - 1;
    while (lo <= hi) {              /* 表内按 (left<<16|right) 升序 */
        int mid = (lo + hi) / 2;
        uint32_t off = base + (uint32_t)mid * 6;
        uint16_t l = rd16(off), r = rd16(off + 2);
        uint32_t key = ((uint32_t)l << 16) | r;
        uint32_t want = ((uint32_t)a << 16) | b;
        if (key == want) {
            int16_t v = rds16(off + 4);
            return fixed_muldiv16(v, (int32_t)ppem, (int32_t)g_font.upem);
        }
        if (key < want) lo = mid + 1;
        else            hi = mid - 1;
    }
    return 0;
}

uint16_t ttf_gid(uint32_t cp) { return glyph_index(cp); }

int ttf_has_cp(uint32_t cp) {
    if (!g_font.loaded) return 0;
    return glyph_index(cp) != 0;
}

/* ---------------- 光栅化 ---------------- */

/* 把 g_cov_cnt 里的计数转成覆盖率并写入调用方缓冲区。 */
static void emit_coverage(uint8_t *cov, int stride, int w, int h) {
    for (int y = 0; y < h; y++) {
        uint8_t *dst = cov + y * stride;
        for (int x = 0; x < w; x++) {
            int n = g_cov_cnt[y][x];       /* 0..16 个 4x4 子采样覆盖 */
            /* 近似 sRGB gamma：提高低覆盖率边缘亮度，让笔画不过细 */
            dst[x] = (uint8_t)(255 - ((16 - n) * (16 - n) * 255 >> 8));
        }
    }
}

/* 扫描线填充：sub_rows 行 × 4x 超采样列。 */
static void scan_fill(int w, int h) {
    int sub_rows = h * 4;
    int max_x = w * 4;

    for (int sy = 0; sy < sub_rows; sy++) {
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

        /* 按 x 排序（单扫描线交点通常很少，插入排序足够） */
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
        if (row < 0 || row >= h) continue;
        for (int i = 0; i + 1 < n; i++) {
            wind += g_cross_dir[i];
            if (wind == 0) continue;
            int32_t a = g_cross[i], b = g_cross[i + 1];
            if (a < 0) a = 0;
            if (b > max_x) b = max_x;
            for (int32_t x4 = a; x4 < b; x4++) {
                int cx = (int)(x4 >> 2);
                if (cx >= 0 && cx < TEXT_MAX_CELL) {
                    uint8_t v = g_cov_cnt[row][cx];
                    if (v < 16) g_cov_cnt[row][cx] = (uint8_t)(v + 1);
                }
            }
        }
    }
}

int ttf_render_glyph(uint32_t cp, uint16_t ppem, uint8_t mode, int xshift4,
                     uint8_t *cov, int stride, int max_w, int max_h,
                     int *out_w, int *out_h, int *out_bx, int *out_by,
                     int32_t *out_adv) {
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (out_bx) *out_bx = 0;
    if (out_by) *out_by = 0;
    if (out_adv) *out_adv = 0;
    if (!g_font.loaded) return 0;

    uint16_t gid = glyph_index(cp);
    if (!gid) return 0;

    int legacy = (mode == TTF_LEGACY_MODE);
    int wide = cp >= 0x2E80;
    int cell_w = legacy ? (wide ? 16 : 8) : 0;
    int cell_h = legacy ? 16 : 0;
    int32_t xscale, yscale, xoff;
    int32_t adv16 = ttf_advance_16_16(cp, ppem);

    uint32_t off = glyph_off(gid);
    uint32_t off2 = glyph_off((uint16_t)(gid + 1));
    int blank = (off2 <= off);          /* 空格等无轮廓字形 */

    int16_t xmin = 0, xmax = 0;
    if (!blank) {
        uint32_t g = g_font.glyf + off;
        xmin = rds16(g + 2);
        xmax = rds16(g + 6);
    }

    g_xshift4 = legacy ? 0 : (xshift4 & 3);

    if (legacy) {
        int32_t base = ((wide ? 16 : 14) << 16) / (int32_t)g_font.upem;
        int32_t bbox_w = xmax - xmin;
        if (bbox_w < 1) bbox_w = 1;
        xscale = base;
        if (bbox_w && ((int64_t)bbox_w * xscale >> 16) > cell_w)
            xscale = (int32_t)((cell_w << 16) / bbox_w);
        yscale = base;
        int32_t inkw = (int32_t)(((int64_t)bbox_w * xscale) >> 16);
        if (inkw > cell_w) inkw = cell_w;
        xoff = (cell_w - inkw) / 2 - (int32_t)(((int64_t)xmin * xscale) >> 16);
    } else {
        if (ppem < 6) ppem = 6;
        if (ppem > TEXT_MAX_PPEM) ppem = TEXT_MAX_PPEM;
        /* ppem 已被钳到 TEXT_MAX_PPEM 以内，ppem<<16 不会溢出 */
        xscale = yscale = (int32_t)(((uint32_t)ppem << 16) / (uint32_t)g_font.upem);
        if (xscale <= 0) xscale = yscale = 1 << 16;

        int asc = ttf_ascent_px(ppem);
        int desc = ttf_descent_px(ppem);
        cell_h = asc + desc;
        if (cell_h < ppem) cell_h = ppem;
        if (cell_h > max_h) cell_h = max_h;
        if (cell_h <= 0) cell_h = 1;

        int32_t bx = (int32_t)(((int64_t)xmin * xscale) >> 16);
        int32_t ex = (int32_t)(((int64_t)xmax * xscale) >> 16);
        cell_w = (int)(ex - bx);
        if (cell_w <= 0) cell_w = 1;
        if (g_xshift4) cell_w += 1;      /* 子像素右移留一列，避免削边 */
        if (cell_w > max_w) cell_w = max_w;
        xoff = -bx;
        if (out_bx) *out_bx = (int16_t)bx;
        if (out_by) {
            /* 位图顶部就在 ascent 处，所以顶边相对基线的偏移 = ascent */
            *out_by = (int16_t)asc;
        }
    }

    if (cell_w <= 0 || cell_h <= 0 || cell_w > TEXT_MAX_CELL ||
        cell_h > TEXT_MAX_CELL || cell_w > max_w || cell_h > max_h)
        return 0;

    g_xscale = xscale;
    g_yscale = yscale;
    g_xoff = xoff;
    g_yoff = 0;
    g_ascent = g_font.ascent;
    g_cell_w = cell_w;
    g_edge_n = 0;

    /* 先清零输出（含空白字形）；整行都清，避免缓存里残留上一个字形的列 */
    for (int y = 0; y < cell_h; y++)
        memset(cov + y * stride, 0, (size_t)stride);

    if (out_w) *out_w = cell_w;
    if (out_h) *out_h = cell_h;
    if (out_adv) *out_adv = adv16;

    if (blank) return 1;

    memset(g_cov_cnt, 0, sizeof(g_cov_cnt));
    g_raw_on[0] = 1;
    emit_glyph(gid, &xf_identity, 0);
    if (!g_edge_n) return 1;

    scan_fill(cell_w, cell_h);
    emit_coverage(cov, stride, cell_w, cell_h);
    return 1;
}

/* ---------------- 加载 ---------------- */

int ttf_load_memory(const uint8_t *data, uint32_t size) {
    if (!data || size < 12) return -1;

    memset(&g_font, 0, sizeof(g_font));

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
    g_font.kern = find_table(dir, num, "kern");
    if (!g_font.head || !g_font.maxp || !g_font.hhea ||
        !g_font.cmap || !g_font.loca || !g_font.glyf)
        return -1;

    g_font.upem = rd16(g_font.head + 18);
    g_font.loca_format = rds16(g_font.head + 50);
    g_font.num_glyphs = rd16(g_font.maxp + 4);
    g_font.ascent = rds16(g_font.hhea + 4);
    g_font.descent = rds16(g_font.hhea + 6);
    g_font.num_hmetrics = rd16(g_font.hhea + 34);
    if (!g_font.upem || !g_font.num_glyphs) return -1;

    g_font.cmap_sub = find_cmap4();
    if (!g_font.cmap_sub) return -1;

    /* kern：找第一个水平、format 0、非 minimum 的子表 */
    if (g_font.kern) {
        uint16_t ntab = rd16(g_font.kern + 2);
        uint32_t st = g_font.kern + 4;
        for (uint16_t i = 0; i < ntab; i++) {
            uint16_t len = rd16(st + 2);
            uint16_t cov = rd16(st + 4);
            int fmt = (cov >> 8) & 0xFF;
            int horizontal = (cov & 0x0001) != 0;
            int minimum = (cov & 0x0002) != 0;
            if (fmt == 0 && horizontal && !minimum) {
                uint16_t np = rd16(st + 6);
                if (np > 0) {
                    g_font.kern_pairs = st + 14;
                    g_font.kern_npairs = np;
                }
                break;
            }
            if (!len) break;
            st += len;
        }
    }

    g_font.loaded = 1;
    return 0;
}

int ttf_loaded(void) {
    return g_font.loaded;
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
     * 比每个进程读入整份字体快得多。 */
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
