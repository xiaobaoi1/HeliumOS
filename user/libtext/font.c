/* libtext/font.c —— 文字引擎：字形图集缓存、回退链、排版、绘制。
 *
 * 分层位置：ttf_font.c 只做"字符 + ppem → 覆盖率位图"，
 * 这里负责：缓存键（face/cp/ppem/mode/phase）、图集装箱、回退链、
 * text_shape 排版、text_draw_run 绘制。
 *
 * 字形存储统一在 libtext/atlas.c 的 1024×1024 8bpp 图集里，
 * 缓存表只存 key + 图集坐标 + 度量，因此稳态文字绘制不再触碰轮廓展平，
 * 也不会每个字形单独 malloc。
 */
#include "libtext/text.h"
#include "ttf_font.h"
#include "syscall.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"

/* ---------- 缓存表 ---------- */

#define TEXT_SETS   128
#define TEXT_WAYS   4
#define TEXT_SLOTS  (TEXT_SETS * TEXT_WAYS)

struct text_cache_entry {
    struct glyph_key key;
    int16_t  ax, ay;        /* 图集左上角 */
    uint16_t w, h;
    int16_t  bx, by;
    int32_t  adv;
    uint32_t stamp;
    uint8_t  used;
};

static struct text_cache_entry g_cache[TEXT_SLOTS];
static uint32_t g_clock;
static struct text_stats g_stats;
static int g_state;                 /* 0 = 未初始化，1 = 就绪，-1 = 失败 */
static uint32_t g_atlas_gen_seen = 1;

/* 渲染临时缓冲：先画在这里，再整块拷进图集 */
static uint8_t g_tmp[TEXT_MAX_CELL * TEXT_MAX_CELL];

/* ---------- Unifont 回退 ---------- */

#define UF_MAX_CP   0x10000u
#define UF_DATA_MAX (2 * 1024 * 1024)

static uint8_t **g_uf_ptr;
static uint8_t  *g_uf_width;
static uint8_t  *g_uf_data;
static uint32_t  g_uf_used;
static int       g_uf_state;        /* 0 = 未尝试，1 = 可用，-1 = 没有 */

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* 按需加载 UNIFONT-17.HEX。只在 TTF 缺字时才付出这份代价。 */
static int unifont_ensure(void) {
    if (g_uf_state) return g_uf_state > 0 ? 0 : -1;
    g_uf_state = -1;

    int fd = fs_open("SYS:/SYSTEM/FONTS/UNIFONT-17.HEX", FS_O_RDONLY);
    if (fd < 0) return -1;

    g_uf_ptr = (uint8_t**)malloc(UF_MAX_CP * sizeof(uint8_t*));
    g_uf_width = (uint8_t*)malloc(UF_MAX_CP);
    g_uf_data = (uint8_t*)malloc(UF_DATA_MAX);
    if (!g_uf_ptr || !g_uf_width || !g_uf_data) {
        if (g_uf_ptr) { free(g_uf_ptr); g_uf_ptr = NULL; }
        if (g_uf_width) { free(g_uf_width); g_uf_width = NULL; }
        if (g_uf_data) { free(g_uf_data); g_uf_data = NULL; }
        fs_close(fd);
        return -1;
    }
    memset(g_uf_ptr, 0, UF_MAX_CP * sizeof(uint8_t*));
    memset(g_uf_width, 0, UF_MAX_CP);
    g_uf_used = 0;

    static char buf[8192];
    char line[160];
    int line_len = 0, loaded = 0;
    for (;;) {
        int n = fs_read(fd, buf, sizeof(buf));
        if (n <= 0) break;
        for (int i = 0; i < n; i++) {
            char c = buf[i];
            if (c != '\n' && c != '\r') {
                if (line_len < (int)sizeof(line) - 1) line[line_len++] = c;
                continue;
            }
            if (!line_len) continue;
            line[line_len] = '\0';
            const char *p = line;
            uint32_t cp = 0;
            int ok = 1;
            while (*p && *p != ':') {
                int v = hexval(*p++);
                if (v < 0) { ok = 0; break; }
                cp = cp * 16 + (uint32_t)v;
            }
            if (!ok || *p != ':' || cp >= UF_MAX_CP) { line_len = 0; continue; }
            p++;
            int hl = 0;
            const char *q = p;
            while (hexval(q[0]) >= 0 && hexval(q[1]) >= 0) { hl += 2; q += 2; }
            int width = (hl == 32) ? 8 : (hl == 64) ? 16 : 0;
            int bytes = hl / 2;
            if (!width || g_uf_used + (uint32_t)bytes > UF_DATA_MAX) {
                line_len = 0; continue;
            }
            uint8_t *dst = g_uf_data + g_uf_used;
            int decode_ok = 1;
            for (int k = 0; k < bytes; k++) {
                int hi = hexval(p[0]), lo = hexval(p[1]);
                if (hi < 0 || lo < 0) { decode_ok = 0; break; }
                dst[k] = (uint8_t)((hi << 4) | lo);
                p += 2;
            }
            if (decode_ok) {
                g_uf_ptr[cp] = dst;
                g_uf_width[cp] = (uint8_t)width;
                g_uf_used += (uint32_t)bytes;
                loaded++;
            }
            line_len = 0;
        }
    }
    fs_close(fd);

    if (!loaded) return -1;
    g_uf_state = 1;
    return 0;
}

static int unifont_has(uint32_t cp) {
    if (g_uf_state <= 0 || !g_uf_ptr || cp >= UF_MAX_CP) return 0;
    return g_uf_ptr[cp] != NULL;
}

static int uf_bit(uint32_t cp, int x, int y) {
    const uint8_t *g = g_uf_ptr[cp];
    int w = g_uf_width[cp];
    int bpr = (w == 16) ? 2 : 1;
    if (!g || x < 0 || y < 0 || x >= w || y >= 16) return 0;
    return (g[y * bpr + (x >> 3)] >> (7 - (x & 7))) & 1;
}

static int render_unifont(uint32_t cp, uint16_t ppem, uint8_t mode,
                          uint8_t *cov, int stride, int *out_w, int *out_h,
                          int32_t *out_adv) {
    if (!unifont_has(cp)) return -1;
    int sw = g_uf_width[cp];

    if (mode == TEXT_MODE_LEGACY) {
        for (int y = 0; y < 16; y++)
            for (int x = 0; x < sw; x++)
                if (uf_bit(cp, x, y)) cov[y * stride + x] = 255;
        *out_w = sw;
        *out_h = 16;
        *out_adv = ((int32_t)sw << 16);
        return 0;
    }

    if (ppem < 6) ppem = 6;
    if (ppem > TEXT_MAX_PPEM) ppem = TEXT_MAX_PPEM;

    int dw = (sw * ppem + 8) / 16;
    int dh = ppem;
    if (dw < 1) dw = 1;
    if (dw > TEXT_MAX_CELL) dw = TEXT_MAX_CELL;
    if (dh > TEXT_MAX_CELL) dh = TEXT_MAX_CELL;

    for (int y = 0; y < dh; y++) {
        int sy = y * 16 / dh;
        for (int x = 0; x < dw; x++) {
            int sx = x * sw / dw;
            if (uf_bit(cp, sx, sy)) cov[y * stride + x] = 255;
        }
    }
    *out_w = dw;
    *out_h = dh;
    *out_adv = ((int32_t)dw << 16);
    return 0;
}

/* 内嵌兜底：空心方框（tofu），任何字符都有可见占位。 */
static int render_tofu(uint16_t ppem, uint8_t mode, uint8_t *cov, int stride,
                       int *out_w, int *out_h, int32_t *out_adv) {
    int w, h;
    if (mode == TEXT_MODE_LEGACY) {
        w = 8; h = 16;
    } else {
        if (ppem < 6) ppem = 6;
        if (ppem > TEXT_MAX_PPEM) ppem = TEXT_MAX_PPEM;
        w = (ppem + 1) / 2;
        if (w < 2) w = 2;
        h = ppem;
        if (w > TEXT_MAX_CELL) w = TEXT_MAX_CELL;
        if (h > TEXT_MAX_CELL) h = TEXT_MAX_CELL;
    }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            if (x == 0 || x == w - 1 || y == 0 || y == h - 1)
                cov[y * stride + x] = 255;
    *out_w = w;
    *out_h = h;
    *out_adv = ((int32_t)w << 16);
    return 0;
}

/* ---------- 回退链 ---------- */

static uint32_t resolve_face(uint32_t cp) {
    if (ttf_has_cp(cp)) return TEXT_FACE_PRIMARY;
    if (unifont_ensure() == 0 && unifont_has(cp)) return TEXT_FACE_FALLBACK;
    return TEXT_FACE_TOFU;
}

/* ---------- 缓存查找 ---------- */

static uint32_t key_hash(const struct glyph_key *k) {
    uint32_t h = k->cp * 2654435761u;
    h ^= ((uint32_t)k->ppem << 16) ^ ((uint32_t)k->mode << 8) ^
         (uint32_t)k->phase;
    h ^= k->face_id * 0x9E3779B1u;
    h ^= h >> 15;
    return h;
}

static int key_equal(const struct glyph_key *a, const struct glyph_key *b) {
    return a->face_id == b->face_id && a->cp == b->cp &&
           a->ppem == b->ppem && a->mode == b->mode && a->phase == b->phase;
}

static struct text_cache_entry *cache_slot(const struct glyph_key *key,
                                           int *hit) {
    uint32_t set = key_hash(key) & (TEXT_SETS - 1);
    struct text_cache_entry *base = &g_cache[set * TEXT_WAYS];

    for (int i = 0; i < TEXT_WAYS; i++) {
        struct text_cache_entry *e = &base[i];
        if (e->used && key_equal(&e->key, key)) {
            *hit = 1;
            return e;
        }
    }
    /* 未命中：空位优先，否则踢掉本组最久未用的 */
    struct text_cache_entry *victim = &base[0];
    for (int i = 0; i < TEXT_WAYS; i++) {
        if (!base[i].used) { victim = &base[i]; break; }
        if (base[i].stamp < victim->stamp) victim = &base[i];
    }
    if (victim->used) g_stats.evictions++;
    victim->used = 0;
    victim->key = *key;
    *hit = 0;
    return victim;
}

/* ---------- 渲染进图集 ---------- */

static int render_key(const struct glyph_key *key, struct text_cache_entry *e) {
    int w = 0, h = 0, bx = 0, by = 0;
    int32_t adv = 0;
    uint8_t mode = key->mode;

    memset(g_tmp, 0, sizeof(g_tmp));

    if (key->face_id == TEXT_FACE_PRIMARY) {
        uint8_t tmode = (mode == TEXT_MODE_LEGACY) ? TTF_LEGACY_MODE :
                        (mode == TEXT_MODE_LCD) ? TTF_LCD_MODE
                                                : TTF_GRAY_MODE;
        int xshift = (mode == TEXT_MODE_LCD) ? (int)key->phase : 0;
        if (!ttf_render_glyph(key->cp, key->ppem, tmode, xshift,
                              g_tmp, TEXT_MAX_CELL, TEXT_MAX_CELL, TEXT_MAX_CELL,
                              &w, &h, &bx, &by, &adv))
            return -1;
    } else if (key->face_id == TEXT_FACE_FALLBACK) {
        if (render_unifont(key->cp, key->ppem, mode, g_tmp, TEXT_MAX_CELL,
                           &w, &h, &adv) != 0)
            return -1;
    } else {
        render_tofu(key->ppem, mode, g_tmp, TEXT_MAX_CELL, &w, &h, &adv);
    }

    int ax = 0, ay = 0;
    if (!text_atlas_alloc(w, h, &ax, &ay)) return -1;

    /* 图集整体回收过：所有旧坐标失效，缓存表作废（e 仍指向本数组） */
    uint32_t gen = text_atlas_generation();
    if (gen != g_atlas_gen_seen) {
        g_atlas_gen_seen = gen;
        memset(g_cache, 0, sizeof(g_cache));
        e->key = *key;
    }

    text_atlas_store(ax, ay, w, h, g_tmp, TEXT_MAX_CELL);

    e->ax = (int16_t)ax;
    e->ay = (int16_t)ay;
    e->w = (uint16_t)w;
    e->h = (uint16_t)h;
    e->bx = (int16_t)bx;
    e->by = (int16_t)by;
    e->adv = adv;
    e->used = 1;
    g_stats.rasterized++;
    return 0;
}

/* ---------- 对外：取字形 ---------- */

static void key_normalize(struct glyph_key *k) {
    if (k->ppem < 6) k->ppem = 6;
    if (k->ppem > TEXT_MAX_PPEM) k->ppem = TEXT_MAX_PPEM;
    if (k->mode > TEXT_MODE_LCD) k->mode = TEXT_MODE_GRAY;
    if (k->mode != TEXT_MODE_LCD) k->phase = 0;
    if (k->phase > 2) k->phase = 2;
}

int text_glyph(const struct glyph_key *key, struct text_glyph *out) {
    if (!key || !out) return -1;
    if (g_state == 0) text_init();
    if (g_state < 0) return -1;

    struct glyph_key k = *key;
    key_normalize(&k);

    int hit = 0;
    struct text_cache_entry *e = cache_slot(&k, &hit);
    if (!hit) {
        if (render_key(&k, e) != 0) {
            g_stats.misses++;
            return -1;
        }
        g_stats.misses++;
    } else {
        g_stats.hits++;
    }

    e->stamp = ++g_clock;
    out->cov = text_atlas_buffer() + (size_t)e->ay * TEXT_ATLAS_W + e->ax;
    out->stride = TEXT_ATLAS_W;
    out->w = e->w;
    out->h = e->h;
    out->key = e->key;
    out->m.advance_x = e->adv;
    out->m.advance_y = 0;
    out->m.bearing_x = e->bx;
    out->m.bearing_y = e->by;
    out->m.width = (int16_t)e->w;
    out->m.height = (int16_t)e->h;
    return 0;
}

int text_glyph_gray(uint32_t cp, uint16_t ppem, struct text_glyph *out) {
    struct glyph_key k;
    memset(&k, 0, sizeof(k));
    k.face_id = resolve_face(cp);
    k.cp = cp;
    k.ppem = ppem;
    k.mode = TEXT_MODE_GRAY;
    return text_glyph(&k, out);
}

int text_legacy_glyph(uint32_t cp, struct text_glyph *out) {
    struct glyph_key k;
    memset(&k, 0, sizeof(k));
    k.face_id = resolve_face(cp);
    k.cp = cp;
    k.ppem = 16;
    k.mode = TEXT_MODE_LEGACY;
    return text_glyph(&k, out);
}

const uint8_t *text_glyph_cell(uint32_t cp, int *stride, int *w, int *h) {
    struct glyph_key k;
    struct text_glyph g;
    memset(&k, 0, sizeof(k));
    k.face_id = resolve_face(cp);
    k.cp = cp;
    k.ppem = 16;
    k.mode = TEXT_MODE_LEGACY;
    if (text_glyph(&k, &g) != 0) return NULL;
    if (stride) *stride = g.stride;
    if (w) *w = g.w;
    if (h) *h = g.h;
    return g.cov;
}

/* ---------- 排版 ---------- */

int text_shape(const char *utf8, uint16_t ppem, uint32_t flags,
               struct text_run *out) {
    (void)flags;
    if (!utf8 || !out) return -1;
    if (g_state == 0) text_init();
    if (g_state < 0) return -1;

    if (ppem < 6) ppem = 6;
    if (ppem > TEXT_MAX_PPEM) ppem = TEXT_MAX_PPEM;

    memset(out, 0, sizeof(*out));
    out->ppem = ppem;
    out->ascent = ttf_ascent_px(ppem);
    out->descent = ttf_descent_px(ppem);

    const unsigned char *p = (const unsigned char *)utf8;
    int32_t pen = 0;
    uint32_t prev_cp = 0;
    uint32_t prev_face = TEXT_FACE_NONE;

    while (*p && out->count < TEXT_MAX_RUN) {
        uint32_t cp;
        int n = text_utf8_decode(p, &cp);
        if (n <= 0) break;
        p += n;
        if (!cp) continue;

        uint32_t face = resolve_face(cp);
        int32_t adv;

        if (face == TEXT_FACE_PRIMARY) {
            if (prev_face == TEXT_FACE_PRIMARY && prev_cp)
                pen += ttf_kern_16_16(prev_cp, cp, ppem);
            adv = ttf_advance_16_16(cp, ppem);
            if (adv <= 0) adv = (int32_t)ppem << 15;
        } else if (face == TEXT_FACE_FALLBACK) {
            int w = unifont_has(cp) ? g_uf_width[cp] : 8;
            /* (w<<16)*ppem/16 = w*ppem*4096，32 位不会溢出 */
            adv = (int32_t)(w * (int)ppem) * 4096;
        } else {
            adv = (int32_t)(((int64_t)((ppem + 1) / 2) << 16));
        }

        struct text_cell *c = &out->cells[out->count++];
        c->cp = cp;
        c->face_id = face;
        c->x = pen;
        c->y = 0;
        c->advance = adv;

        pen += adv;
        prev_cp = cp;
        prev_face = face;
    }

    out->width = pen;
    return 0;
}

int text_measure(const char *utf8, uint16_t ppem) {
    struct text_run run;
    if (text_shape(utf8, ppem, 0, &run) != 0) return 0;
    return (int)((run.width + 0xFFFF) >> 16);
}

/* ---------- 绘制 ---------- */

static uint8_t g_gamma[3][256];
static int g_gamma_ready;
static int g_lcd_enabled = 1;

static void gamma_init(void) {
    if (g_gamma_ready) return;
    for (int c = 0; c < 3; c++)
        for (int i = 0; i < 256; i++) g_gamma[c][i] = (uint8_t)i;
    g_gamma_ready = 1;
}

/* 百分比 → 覆盖率修正（>100 提亮低覆盖边，<100 压暗）。 */
void text_set_gamma(int gamma_r_pct, int gamma_g_pct, int gamma_b_pct) {
    int pct[3] = { gamma_r_pct, gamma_g_pct, gamma_b_pct };
    gamma_init();
    for (int c = 0; c < 3; c++) {
        int p = pct[c];
        if (p < 50) p = 50;
        if (p > 200) p = 200;
        for (int i = 0; i < 256; i++) {
            int v;
            if (p >= 100) v = i + (255 - i) * (p - 100) / 100;
            else          v = i * p / 100;
            if (v < 0) v = 0;
            if (v > 255) v = 255;
            g_gamma[c][i] = (uint8_t)v;
        }
    }
}

void text_set_lcd(int enable) { g_lcd_enabled = enable ? 1 : 0; }
int  text_lcd_enabled(void) { return g_lcd_enabled; }

/* 单通道字形：直接按覆盖率混合。 */
static void draw_cell_gray(struct text_target *t, const struct text_glyph *g,
                           int gx, int gy, unsigned int fg, unsigned int bg,
                           int bg_opaque) {
    int fr = (fg >> 16) & 255, fgc = (fg >> 8) & 255, fb = fg & 255;
    int br = (bg >> 16) & 255, bgc = (bg >> 8) & 255, bb = bg & 255;

    for (int r = 0; r < g->h; r++) {
        int py = gy + r;
        if (py < 0 || py >= t->h) continue;
        if (t->clip_on && (py < t->clip_y0 || py >= t->clip_y1)) continue;
        const uint8_t *src = g->cov + (size_t)r * g->stride;
        unsigned int *dst = t->pixels + (size_t)py * t->stride;
        for (int c = 0; c < g->w; c++) {
            int px = gx + c;
            if (px < 0 || px >= t->w) continue;
            if (t->clip_on && (px < t->clip_x0 || px >= t->clip_x1)) continue;
            int a = g_gamma[1][src[c]];
            if (bg_opaque && !a) { dst[px] = bg; continue; }
            if (!a) continue;
            if (a == 255) { dst[px] = fg; continue; }
            unsigned int d = bg_opaque ? bg : dst[px];
            int dr = (d >> 16) & 255, dg = (d >> 8) & 255, db = d & 255;
            int rr = dr + ((fr - dr) * a >> 8);
            int gg = dg + ((fgc - dg) * a >> 8);
            int bbl = db + ((fb - db) * a >> 8);
            dst[px] = ((unsigned)rr << 16) | ((unsigned)gg << 8) | (unsigned)bbl;
        }
    }
    (void)br; (void)bgc; (void)bb;
}

/* 三相位字形：R/G/B 各自取对应相位的覆盖率。 */
static void draw_cell_lcd(struct text_target *t, const struct text_glyph *ph[3],
                          int gx, int gy, unsigned int fg, unsigned int bg,
                          int bg_opaque) {
    int fr = (fg >> 16) & 255, fgc = (fg >> 8) & 255, fb = fg & 255;
    const struct text_glyph *ref = ph[1] ? ph[1] : ph[0];
    if (!ref) return;

    for (int r = 0; r < ref->h; r++) {
        int py = gy + r;
        if (py < 0 || py >= t->h) continue;
        if (t->clip_on && (py < t->clip_y0 || py >= t->clip_y1)) continue;
        unsigned int *dst = t->pixels + (size_t)py * t->stride;
        for (int c = 0; c < ref->w; c++) {
            int px = gx + c;
            if (px < 0 || px >= t->w) continue;
            if (t->clip_on && (px < t->clip_x0 || px >= t->clip_x1)) continue;

            int ar = 0, ag = 0, ab = 0;
            if (ph[0] && c < ph[0]->w) ar = g_gamma[0][ph[0]->cov[(size_t)r * ph[0]->stride + c]];
            if (ph[1] && c < ph[1]->w) ag = g_gamma[1][ph[1]->cov[(size_t)r * ph[1]->stride + c]];
            if (ph[2] && c < ph[2]->w) ab = g_gamma[2][ph[2]->cov[(size_t)r * ph[2]->stride + c]];

            if (!ar && !ag && !ab) {
                if (bg_opaque) dst[px] = bg;
                continue;
            }
            unsigned int d = bg_opaque ? bg : dst[px];
            int dr = (d >> 16) & 255, dg = (d >> 8) & 255, db = d & 255;
            int rr = dr + ((fr - dr) * ar >> 8);
            int gg = dg + ((fgc - dg) * ag >> 8);
            int bb = db + ((fb - db) * ab >> 8);
            dst[px] = ((unsigned)rr << 16) | ((unsigned)gg << 8) | (unsigned)bb;
        }
    }
}

/* 取某个 cp 在指定 mode/phase 下的字形；失败返回 NULL。 */
static const struct text_glyph *fetch_glyph(uint32_t cp, uint16_t ppem,
                                            uint8_t mode, uint8_t phase,
                                            struct text_glyph *storage,
                                            uint32_t face) {
    struct glyph_key k;
    memset(&k, 0, sizeof(k));
    k.face_id = face;
    k.cp = cp;
    k.ppem = ppem;
    k.mode = mode;
    k.phase = phase;
    if (text_glyph(&k, storage) != 0) return NULL;
    return storage;
}

int text_draw_run(const struct text_run *run, struct text_target *t,
                  int x, int y, unsigned int fg, unsigned int bg,
                  int bg_opaque, int lcd) {
    if (!run || !t || !t->pixels) return -1;
    if (g_state == 0) text_init();
    if (g_state < 0) return -1;
    gamma_init();

    int use_lcd = (lcd && g_lcd_enabled);
    uint16_t ppem = run->ppem ? run->ppem : 16;

    for (uint32_t i = 0; i < run->count; i++) {
        const struct text_cell *cell = &run->cells[i];
        int pen = x + (int)(cell->x >> 16);

        if (use_lcd) {
            struct text_glyph g0, g1, g2;
            const struct text_glyph *ph[3];
            ph[0] = fetch_glyph(cell->cp, ppem, TEXT_MODE_LCD, 0, &g0, cell->face_id);
            ph[1] = fetch_glyph(cell->cp, ppem, TEXT_MODE_LCD, 1, &g1, cell->face_id);
            ph[2] = fetch_glyph(cell->cp, ppem, TEXT_MODE_LCD, 2, &g2, cell->face_id);
            if (!ph[0] && !ph[1] && !ph[2]) continue;
            const struct text_glyph *ref = ph[1] ? ph[1] : (ph[0] ? ph[0] : ph[2]);
            draw_cell_lcd(t, ph, pen + ref->m.bearing_x, y - ref->m.bearing_y,
                          fg, bg, bg_opaque);
        } else {
            struct text_glyph g;
            if (!fetch_glyph(cell->cp, ppem, TEXT_MODE_GRAY, 0, &g, cell->face_id))
                continue;
            draw_cell_gray(t, &g, pen + g.m.bearing_x, y - g.m.bearing_y,
                           fg, bg, bg_opaque);
        }
    }
    return (int)((run->width + 0xFFFF) >> 16);
}

int text_draw_text(struct text_target *t, int x, int y, const char *utf8,
                   uint16_t ppem, unsigned int fg, unsigned int bg,
                   int bg_opaque, int lcd) {
    struct text_run run;
    if (text_shape(utf8, ppem, 0, &run) != 0) return -1;
    return text_draw_run(&run, t, x, y, fg, bg, bg_opaque, lcd);
}

/* ---------- 兼容层：16 行固定单元 ---------- */

/* 老接口要求 stride 固定 16、指向连续 16×16 缓冲。
 * 现在统一走图集，这里做一次拷贝，只留给还没迁移的调用点。 */
const uint8_t *text_legacy_cov(uint32_t cp) {
    static uint8_t shim[16 * 16];
    int stride = 0, w = 0, h = 0;
    const uint8_t *c = text_glyph_cell(cp, &stride, &w, &h);
    if (!c) return NULL;
    memset(shim, 0, sizeof(shim));
    for (int r = 0; r < 16 && r < h; r++)
        memcpy(shim + r * 16, c + (size_t)r * stride, (size_t)(w < 16 ? w : 16));
    return shim;
}

int text_legacy_width(uint32_t cp) {
    int stride = 0, w = 0, h = 0;
    if (!text_glyph_cell(cp, &stride, &w, &h)) return 0;
    return w;
}

/* 1bpp 打包位：给仍在读裸位的旧应用（7zgui/calc/netsurf/taskmgr）。 */
#define TEXT_BITS_SLOTS 16

struct text_bits {
    uint32_t cp;
    uint8_t  width;
    uint8_t  bits[32];
    uint32_t stamp;
    uint8_t  used;
};

static struct text_bits g_bits[TEXT_BITS_SLOTS];
static uint32_t g_bits_clock;

const uint8_t *text_legacy_bits(uint32_t cp, int *width) {
    uint32_t slot = (cp * 2654435761u >> 8) % TEXT_BITS_SLOTS;
    struct text_bits *b = &g_bits[slot];
    if (b->used && b->cp == cp) {
        if (width) *width = b->width;
        b->stamp = ++g_bits_clock;
        return b->bits;
    }

    int stride = 0, w = 0, h = 0;
    const uint8_t *cov = text_glyph_cell(cp, &stride, &w, &h);
    if (!cov) return NULL;

    int bpr = (w > 8) ? 2 : 1;
    memset(b->bits, 0, sizeof(b->bits));
    for (int r = 0; r < 16 && r < h; r++) {
        for (int x = 0; x < w; x++) {
            if (cov[(size_t)r * stride + x] >= 180)
                b->bits[r * bpr + (x >> 3)] |= (uint8_t)(0x80 >> (x & 7));
        }
    }
    b->cp = cp;
    b->width = (uint8_t)w;
    b->used = 1;
    b->stamp = ++g_bits_clock;
    if (width) *width = w;
    return b->bits;
}

/* ---------- UTF-8 ---------- */

int text_utf8_decode(const unsigned char *s, uint32_t *cp) {
    if (!s || !*s) { if (cp) *cp = 0; return 0; }
    uint8_t c = s[0];
    if (c < 0x80) { if (cp) *cp = c; return 1; }
    int n = (c & 0xE0) == 0xC0 ? 2 :
            (c & 0xF0) == 0xE0 ? 3 :
            (c & 0xF8) == 0xF0 ? 4 : 1;
    uint32_t v = n == 2 ? (c & 0x1F) : n == 3 ? (c & 0x0F) : (c & 0x07);
    for (int i = 1; i < n; i++) {
        if ((s[i] & 0xC0) != 0x80) { if (cp) *cp = '?'; return 1; }
        v = (v << 6) | (s[i] & 0x3F);
    }
    if (cp) *cp = v;
    return n;
}

/* ---------- 阶段 6：DPI / 配置 / 度量命中 ---------- */

static int g_dpi = 96;

void text_set_dpi(int dpi) {
    if (dpi < 48) dpi = 48;
    if (dpi > 384) dpi = 384;
    g_dpi = dpi;
}

int text_dpi(void) { return g_dpi; }

int text_ppem_from_points(int points) {
    if (points <= 0) return 0;
    return (points * g_dpi + 36) / 72;
}

static int utf8_len_of(uint32_t cp) {
    if (cp < 0x80) return 1;
    if (cp < 0x800) return 2;
    if (cp < 0x10000) return 3;
    return 4;
}

int text_hit_index(const struct text_run *run, int px) {
    if (!run) return 0;
    int bytes = 0;
    for (uint32_t i = 0; i < run->count; i++) {
        const struct text_cell *c = &run->cells[i];
        int x0 = (int)(c->x >> 16);
        int x1 = (int)((c->x + c->advance) >> 16);
        if (px < x1 || i + 1 == run->count) {
            /* 落在这一格：按半格判断插在前面还是后面 */
            if (px < x0 + (x1 - x0) / 2) return bytes;
            return bytes + utf8_len_of(c->cp);
        }
        bytes += utf8_len_of(c->cp);
    }
    return bytes;
}

int text_caret_x(const struct text_run *run, int byte_index) {
    if (!run) return 0;
    if (byte_index <= 0) return 0;
    int bytes = 0;
    for (uint32_t i = 0; i < run->count; i++) {
        const struct text_cell *c = &run->cells[i];
        int len = utf8_len_of(c->cp);
        if (bytes + len > byte_index) return (int)(c->x >> 16);
        bytes += len;
    }
    return (int)((run->width + 0xFFFF) >> 16);
}

/* 极简 key=value 解析：lcd=0/1、gamma=r,g,b（百分比）、dpi=96 */
int text_config_load(void) {
    const char *home = getenv("USERPROFILE");
    char fb[128];
    char path[256];
    if (!home || !home[0]) {
        snprintf(fb, sizeof(fb), "SYS:\\USERS\\%s", "test");
        home = fb;
    }
    snprintf(path, sizeof(path), "%s\\TEXT.CFG", home);

    int fd = fs_open(path, FS_O_RDONLY);
    if (fd < 0) return -1;
    char buf[256];
    int n = fs_read(fd, buf, sizeof(buf) - 1);
    fs_close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';

    int lcd = -1, dpi = 0, gr = 0, gg = 0, gb = 0, have_gamma = 0;
    char *p = buf;
    while (*p) {
        char line[96];
        int len = 0;
        while (*p && *p != '\n' && *p != '\r') {
            if (len < (int)sizeof(line) - 1) line[len++] = *p;
            p++;
        }
        line[len] = '\0';
        if (*p) p++;

        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = line;
        char *val = eq + 1;
        while (*key == ' ' || *key == '\t') key++;
        while (*val == ' ' || *val == '\t') val++;

        if (strcmp(key, "lcd") == 0) {
            lcd = (*val == '1') ? 1 : (*val == '0' ? 0 : -1);
        } else if (strcmp(key, "dpi") == 0) {
            dpi = 0;
            while (*val >= '0' && *val <= '9') dpi = dpi * 10 + (*val++ - '0');
        } else if (strcmp(key, "gamma") == 0) {
            int idx = 0;
            int *dst[3] = { &gr, &gg, &gb };
            while (*val && idx < 3) {
                int v = 0;
                while (*val >= '0' && *val <= '9') v = v * 10 + (*val++ - '0');
                *dst[idx]++ = v;
                idx++;
                if (*val == ',') val++;
            }
            have_gamma = (idx == 3);
        }
    }

    if (lcd >= 0) text_set_lcd(lcd);
    if (dpi > 0) text_set_dpi(dpi);
    if (have_gamma) text_set_gamma(gr, gg, gb);
    return 0;
}

/* ---------- 生命周期 / 统计 ---------- */

int text_init(void) {
    if (g_state != 0) return g_state > 0 ? 0 : -1;

    g_state = -1;
    text_atlas_reset();
    g_atlas_gen_seen = text_atlas_generation();

    if (ttf_load("SYS:/SYSTEM/FONTS/DEFAULT.TTF") == 0) {
        g_state = 1;
        text_config_load();
        return 0;
    }
    /* 没有 TTF 也要能用：回退链只要有 unifont 就能出字 */
    if (unifont_ensure() == 0) {
        g_state = 1;
        return 0;
    }
    return -1;
}

int text_ready(void) { return g_state > 0; }

int text_face_loaded(uint32_t face_id) {
    if (face_id == TEXT_FACE_PRIMARY) return ttf_loaded();
    if (face_id == TEXT_FACE_FALLBACK) return unifont_ensure() == 0;
    return 1;
}

uint32_t text_primary_upem(void) { return (uint32_t)ttf_upem(); }

const struct text_stats *text_get_stats(void) { return &g_stats; }

void text_reset_stats(void) { memset(&g_stats, 0, sizeof(g_stats)); }
