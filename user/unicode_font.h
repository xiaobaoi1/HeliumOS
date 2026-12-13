#ifndef USER_UNICODE_FONT_H
#define USER_UNICODE_FONT_H

#include <stdint.h>

int ufont_load(void);
int ufont_loaded(void);
/* 返回 cp 的位图；未加载、超出范围或没有字形时返回 NULL。 */

const uint8_t *ufont_glyph(uint32_t cp);

/* 8 位覆盖率字形（16 行 × 16 字节，行 stride=16）。
 * TTF 命中时返回抗锯齿覆盖率；回退 hex 时把 1bpp 扩展为 0/255。
 * 返回 NULL 表示没有字形。 */
const uint8_t *ufont_glyph_cov(uint32_t cp);
/* 迁移期接口：cov 直接指向字形图集，stride 由参数返回（不再固定 16）。 */
const uint8_t *ufont_glyph_cell(uint32_t cp, int *stride, int *w, int *h);
/* 返回 cp 的像素宽度；0 表示未加载、超范围或未知宽度，
 * 调用方必须自行 fallback（通常 8px 或 '?' 的宽度）。 */

int ufont_width(uint32_t cp);

/* Decode one UTF-8 sequence. Returns byte count (>=1) and stores codepoint. */
int ufont_utf8_decode(const unsigned char *s, uint32_t *cp);

#endif
