#ifndef LIBTEXT_TEXT_H
#define LIBTEXT_TEXT_H

/* libtext —— 用户态文字引擎（对应 Windows 的 DirectWrite 层）
 *
 * 分层：
 *   ttf_font.c      字体解析 + 轮廓展平 + 扫描线光栅化（无缓存，参数化 ppem）
 *   libtext/font.c  字形缓存（键含 face/cp/ppem/mode/phase）、回退链、排版
 *   unicode_font.c  旧接口适配层（ufont_* 转发到这里）
 *
 * 单位约定（阶段 0 冻结）：
 *   - 跨模块位置/advance 用 16.16 定点（int32_t）
 *   - 位图尺寸、bearing 用整数像素
 *   - 所有结构体字段固定宽度，x64 下布局不变
 */

#include <stdint.h>

/* ---------- 阶段 0：冻结的 ABI ---------- */

#define TEXT_MODE_LEGACY 0   /* 16 行固定单元（8/16 宽），兼容历史 UI 排版 */
#define TEXT_MODE_GRAY   1   /* 灰度抗锯齿，按 ppem 渲染 */
#define TEXT_MODE_LCD    2   /* 子像素（3 相位），按 ppem 渲染 */

#define TEXT_PHASE_NONE  0
#define TEXT_PHASE_RGB   0   /* LCD 相位：水平偏移 -1/3、0、+1/3 像素 */
#define TEXT_PHASE_0     0
#define TEXT_PHASE_1     1
#define TEXT_PHASE_2     2

#define TEXT_MAX_PPEM    48
#define TEXT_MAX_CELL    48      /* 单字形位图最大边长（含 padding） */
#define TEXT_MAX_RUN     256

#define TEXT_FACE_NONE   0xFFFFFFFFu
#define TEXT_FACE_PRIMARY 0u     /* SYS:/SYSTEM/FONTS/DEFAULT.TTF */
#define TEXT_FACE_FALLBACK 1u    /* UNIFONT-17.HEX 位图回退 */
#define TEXT_FACE_TOFU    2u     /* 内嵌兜底（程序化方框） */

struct glyph_key {
    uint32_t face_id;
    uint32_t cp;
    uint16_t ppem;
    uint8_t  mode;
    uint8_t  phase;
};

/* 字形度量：advance 16.16，bearing 为整数像素。
 * bearing_x 是位图左边相对笔位的偏移（通常为负），
 * bearing_y 是位图顶边相对基线的偏移（向上为正）。 */
struct glyph_metrics {
    int32_t advance_x;
    int32_t advance_y;
    int16_t bearing_x;
    int16_t bearing_y;
    int16_t width;
    int16_t height;
};

/* 排版结果的一个字形单元。 */
struct text_cell {
    uint32_t cp;
    uint32_t face_id;
    int32_t  x;         /* 16.16，相对行首 */
    int32_t  y;         /* 16.16，相对基线 */
    int32_t  advance;   /* 16.16 */
};

struct text_run {
    int32_t  width;      /* 16.16，总宽度 */
    int32_t  ascent;     /* 像素，基线上方高度 */
    int32_t  descent;    /* 像素，基线下方高度 */
    uint16_t ppem;
    uint16_t count;
    struct text_cell cells[TEXT_MAX_RUN];
};

/* ---------- 运行时数据结构（内部，不跨进程共享） ---------- */

/* 取字形结果：cov 指向缓存内部，下一次 text_glyph() 可能回收，不要长期持有。 */
struct text_glyph {
    const uint8_t *cov;
    int stride;
    int w, h;
    struct glyph_metrics m;
    struct glyph_key key;
};

/* ---------- API ---------- */

/* 初始化字体链。返回 0 表示至少有一个可用 face。可重复调用。 */
int  text_init(void);
int  text_ready(void);

/* 字形取用（命中缓存直接返回；未命中则光栅化并写入缓存）。 */
int  text_glyph(const struct glyph_key *key, struct text_glyph *out);

/* 简写：取指定 ppem 的灰度字形。 */
int  text_glyph_gray(uint32_t cp, uint16_t ppem, struct text_glyph *out);

/* 排版：单行 UTF-8 → 字形序列 + 16.16 位置。flags 预留（0 = 默认）。 */
int  text_shape(const char *utf8, uint16_t ppem, uint32_t flags,
                struct text_run *out);

/* 度量：整行宽度（像素，向上取整）。 */
int  text_measure(const char *utf8, uint16_t ppem);

/* 兼容层：历史 UI 的 16 行固定单元（ppem 16 / LEGACY）。 */
const uint8_t *text_legacy_cov(uint32_t cp);
int  text_legacy_width(uint32_t cp);

/* 历史 1bpp 位图（终端类老应用使用）：返回按 8/16 宽度打包的位。 */
const uint8_t *text_legacy_bits(uint32_t cp, int *width);

int  text_utf8_decode(const unsigned char *s, uint32_t *cp);

/* 字体链状态（诊断/测试用）。 */
int  text_face_loaded(uint32_t face_id);
uint32_t text_primary_upem(void);

/* 缓存统计（阶段 2 起用于评审命中率）。 */
struct text_stats {
    uint32_t hits;
    uint32_t misses;
    uint32_t evictions;
    uint32_t rasterized;
};
const struct text_stats *text_get_stats(void);
void text_reset_stats(void);

/* ---------- 阶段 2：字形图集 / 绘制 ---------- */

#define TEXT_ATLAS_W 1024
#define TEXT_ATLAS_H 1024

uint8_t *text_atlas_buffer(void);
void     text_atlas_reset(void);
uint32_t text_atlas_generation(void);
int      text_atlas_alloc(int w, int h, int *x, int *y);
void     text_atlas_store(int x, int y, int w, int h,
                          const uint8_t *src, int src_stride);

/* 带 stride 的字形单元：cov 直接指向图集（stride = TEXT_ATLAS_W）。
 * 迁移期的首选接口；老接口 text_legacy_cov 仍保留（拷贝成本）。 */
const uint8_t *text_glyph_cell(uint32_t cp, int *stride, int *w, int *h);

/* 解析回退链后取 LEGACY 单元字形（供 libdraw / 迁移期调用点使用）。 */
int text_legacy_glyph(uint32_t cp, struct text_glyph *out);

/* 绘制目标：0x00RRGGBB 直通表面（阶段 3 起统一为预乘 ARGB） */
struct text_target {
    unsigned int *pixels;
    int w, h, stride;        /* stride 为像素数 */
    int clip_on;
    int clip_x0, clip_y0, clip_x1, clip_y1;
};

/* 在基线上绘制一个排版好的 run。bg_opaque=1 时先用 bg 填字格，
 * lcd=1 时按三相位逐通道混合。 */
int  text_draw_run(const struct text_run *run, struct text_target *t,
                   int x, int y, unsigned int fg, unsigned int bg,
                   int bg_opaque, int lcd);
int  text_draw_text(struct text_target *t, int x, int y, const char *utf8,
                    uint16_t ppem, unsigned int fg, unsigned int bg,
                    int bg_opaque, int lcd);

/* LCD / Gamma / DPI 参数（阶段 6 由设置应用写入 %USERPROFILE%\TEXT.CFG，
 * text_init 时自动读取；也可以运行时直接调用下面的 setter）。 */
void text_set_gamma(int gamma_r_pct, int gamma_g_pct, int gamma_b_pct);
void text_set_lcd(int enable);
int  text_lcd_enabled(void);
void text_set_dpi(int dpi);
int  text_dpi(void);
/* 由字号（磅）换算 ppem：ppem = pt * dpi / 72 */
int  text_ppem_from_points(int points);

/* 排版度量辅助：命中测试与光标定位（阶段 6） */
int  text_hit_index(const struct text_run *run, int px);   /* 返回字节偏移 */
int  text_caret_x(const struct text_run *run, int byte_index);

/* 读 %USERPROFILE%\\TEXT.CFG（text_init 内部调用，也可手动重读） */
int  text_config_load(void);

/* ---------- ABI 锁定 ---------- */
_Static_assert(sizeof(struct glyph_key) == 12, "glyph_key must stay 12 bytes");
_Static_assert(sizeof(struct glyph_metrics) == 16, "glyph_metrics must stay 16 bytes");
_Static_assert(sizeof(struct text_cell) == 20, "text_cell must stay 20 bytes");
_Static_assert(__builtin_offsetof(struct glyph_key, ppem) == 8, "glyph_key layout");
_Static_assert(__builtin_offsetof(struct text_cell, advance) == 16, "text_cell layout");

#endif /* LIBTEXT_TEXT_H */
