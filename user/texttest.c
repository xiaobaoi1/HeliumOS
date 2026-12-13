/* texttest —— libtext 自检：不依赖图形界面，直接把字体引擎的状态打出来。
 *
 * 覆盖阶段 1 的出口条件：
 *   - 字体链（TTF 主字体 / UNIFONT 回退 / tofu 兜底）是否就位
 *   - 不同 ppem 下的 advance 是否来自 hmtx（而不是硬编码 8/16）
 *   - kern 表是否生效
 *   - text_shape() 的 16.16 排版是否稳定
 *   - 缓存命中统计
 */
#include "libtext/text.h"
#include "ttf_font.h"
#include "syscall.h"
#include "stdio.h"
#include "string.h"

static void print_fixed(int32_t v) {
    int32_t neg = v < 0;
    int32_t a = neg ? -v : v;
    printf("%s%d.%02d", neg ? "-" : "", (int)(a >> 16),
           (int)(((a & 0xFFFF) * 100) >> 16));
}

static void show_advances(const char *s, uint16_t ppem) {
    printf("  ppem %2u:", (unsigned)ppem);
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        uint32_t cp;
        int n = text_utf8_decode(p, &cp);
        struct text_run run;
        char one[8];
        memcpy(one, p, (size_t)n);
        one[n] = '\0';
        text_shape(one, ppem, 0, &run);
        printf(" U+%04X=", (unsigned)cp);
        print_fixed(run.cells[0].advance);
        p += n;
    }
    printf("\n");
}

int main(void) {
    printf("\n=== libtext selftest ===\n");

    if (text_init() != 0) {
        printf("text_init FAILED (没有可用字体)\n");
        return 1;
    }
    printf("upem        : %u\n", (unsigned)text_primary_upem());
    printf("face ttf    : %s\n", text_face_loaded(TEXT_FACE_PRIMARY) ? "yes" : "no");
    printf("face unifont: %s\n", text_face_loaded(TEXT_FACE_FALLBACK) ? "yes" : "no");
    printf("ascent/descent @16px: %d/%d\n",
           ttf_ascent_px(16), ttf_descent_px(16));

    printf("\nadvance 来自 hmtx（16.16 定点，%d 号字为像素）:\n", 16);
    show_advances("iWmAV", 12);
    show_advances("iWmAV", 16);
    show_advances("iWmAV", 24);
    show_advances("\xE4\xB8\xAD\xE6\x96\x87", 16);   /* 中文 */

    printf("\nkern A/V @24: ");
    print_fixed(ttf_kern_16_16('A', 'V', 24));
    printf("   @16: ");
    print_fixed(ttf_kern_16_16('A', 'V', 16));
    printf("\n");

    struct text_run run;
    const char *sample = "AV To \xE4\xB8\xAD\xE6\x96\x87";
    if (text_shape(sample, 16, 0, &run) == 0) {
        printf("\ntext_shape(\"%s\") ppem=%u cells=%u width=",
               sample, (unsigned)run.ppem, (unsigned)run.count);
        print_fixed(run.width);
        printf("px ascent=%d descent=%d\n", (int)run.ascent, (int)run.descent);
        for (uint32_t i = 0; i < run.count && i < 6; i++) {
            printf("  [%u] U+%04X face=%u x=", (unsigned)i,
                   (unsigned)run.cells[i].cp, (unsigned)run.cells[i].face_id);
            print_fixed(run.cells[i].x);
            printf(" adv=");
            print_fixed(run.cells[i].advance);
            printf("\n");
        }
        printf("text_measure = %d px\n", text_measure(sample, 16));
    } else {
        printf("text_shape FAILED\n");
    }

    /* 缓存命中率：稳态重复取同一批字形 */
    text_reset_stats();
    uint32_t cp_list[] = { 'A', 'V', 'i', 'W', 0x4E2D, 0x6587, ' ', '.' };
    int cps = (int)(sizeof(cp_list) / sizeof(cp_list[0]));
    for (int round = 0; round < 100; round++) {
        for (int i = 0; i < cps; i++) {
            struct text_glyph g;
            text_glyph_gray(cp_list[i], 16, &g);
        }
    }
    const struct text_stats *st = text_get_stats();
    uint32_t total = st->hits + st->misses;
    printf("\ncache: hits=%u misses=%u evict=%u raster=%u  hit_rate=%u%%\n",
           (unsigned)st->hits, (unsigned)st->misses, (unsigned)st->evictions,
           (unsigned)st->rasterized,
           total ? (unsigned)((st->hits * 100) / total) : 0u);

    /* 阶段 2：图集绘制（灰度 + LCD 三相位） */
    static unsigned int fb_gray[96 * 24];
    static unsigned int fb_lcd[96 * 24];
    struct text_target tg;
    tg.pixels = fb_gray; tg.w = 96; tg.h = 24; tg.stride = 96; tg.clip_on = 0;

    struct text_run small;
    text_shape("AV", 16, 0, &small);
    for (int i = 0; i < 96 * 24; i++) { fb_gray[i] = 0x000000; fb_lcd[i] = 0x000000; }

    int adv_px = text_draw_run(&small, &tg, 2, 16, 0x00FFFFFF, 0x000000, 1, 0);
    int ink = 0;
    for (int i = 0; i < 96 * 24; i++) if (fb_gray[i] != 0) ink++;
    printf("\ndraw gray: adv=%d ink_px=%d\n", adv_px, ink);

    struct text_target tl = tg;
    tl.pixels = fb_lcd;
    text_draw_run(&small, &tl, 2, 16, 0x00FFFFFF, 0x000000, 1, 1);
    int fringe = 0, lcd_ink = 0;
    for (int i = 0; i < 96 * 24; i++) {
        unsigned int c = fb_lcd[i];
        if (c != 0) lcd_ink++;
        int r = (c >> 16) & 255, b = c & 255;
        if (r != b) fringe++;
    }
    printf("draw lcd : ink_px=%d  subpixel_fringe_px=%d  (lcd=%d)\n",
           lcd_ink, fringe, text_lcd_enabled());
    printf("atlas    : %dx%d = %d KB\n", TEXT_ATLAS_W, TEXT_ATLAS_H,
           (TEXT_ATLAS_W * TEXT_ATLAS_H) / 1024);

    /* 兼容层：老 UI 依赖的 16 行固定单元 */
    printf("\nlegacy: width(A)=%d width(中)=%d cov(%s)\n",
           text_legacy_width('A'), text_legacy_width(0x4E2D),
           text_legacy_cov('A') ? "ok" : "null");
    const uint8_t *bits = text_legacy_bits('A', NULL);
    printf("legacy bits(A)=%s\n", bits ? "ok" : "null");

    /* 阶段 6：DPI / 度量命中 / 配置 */
    printf("\ndpi=%d  ppem(12pt)=%d\n", text_dpi(), text_ppem_from_points(12));
    struct text_run hrun;
    text_shape("Hello", 16, 0, &hrun);
    printf("hit(0px)=%d hit(10px)=%d hit(200px)=%d caret(0)=%d caret(3)=%d\n",
           text_hit_index(&hrun, 0), text_hit_index(&hrun, 10),
           text_hit_index(&hrun, 200),
           text_caret_x(&hrun, 0), text_caret_x(&hrun, 3));

    printf("=== selftest done ===\n");
    return 0;
}
