/* unicode_font.c —— 历史字体接口适配层。
 *
 * 真正的实现已迁到 libtext（缓存/回退链/排版）和 ttf_font（光栅化）。
 * 这里只保留旧 API（ufont_*）的转发，让 mui / wm / desktop_gfx / 老应用
 * 不用改一行代码就能吃到新引擎：分字号、kern、LRU、回退链都在 libtext 里。
 *
 * 阶段 1 还拆掉了原来的两份重复缓存：
 *   - 画 16 行 coverage 的 conv 缓存（ufont_glyph_cov 里）——现在只有 libtext 一处缓存
 *   - 1bpp 打包位的换算改成 libtext 的旁路小缓存（text_legacy_bits）
 */
#include <stddef.h>

#include "unicode_font.h"
#include "libtext/text.h"

int ufont_load(void) {
    return text_init();
}

int ufont_loaded(void) {
    return text_ready();
}

const uint8_t *ufont_glyph(uint32_t cp) {
    return text_legacy_bits(cp, NULL);
}

const uint8_t *ufont_glyph_cov(uint32_t cp) {
    /* 兼容：拷回连续的 16×16 缓冲（旧调用点还没迁移时用） */
    return text_legacy_cov(cp);
}

const uint8_t *ufont_glyph_cell(uint32_t cp, int *stride, int *w, int *h) {
    return text_glyph_cell(cp, stride, w, h);
}

int ufont_width(uint32_t cp) {
    return text_legacy_width(cp);
}

int ufont_utf8_decode(const unsigned char *s, uint32_t *cp) {
    return text_utf8_decode(s, cp);
}
