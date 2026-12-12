#ifndef TTF_FONT_H
#define TTF_FONT_H

#include <stdint.h>

/* 运行时 TrueType 字体引擎。
 * 字形统一渲染为 16 行、1bpp 位图：半角 8x16（16 字节），全角 16x16（32 字节）。
 * 这样现有的 ufont 绘制/排版代码无需改动。 */

/* 从文件系统加载（SYS:/... 路径）。成功返回 0。 */
int ttf_load(const char *path);

/* 直接从内存加载（内存需在字体生命周期内保持有效）。成功返回 0。 */
int ttf_load_memory(const uint8_t *data, uint32_t size);

int ttf_loaded(void);

/* 返回 16 行 × 16 字节的 8 位覆盖率位图（行 stride=16，0=透明，255=不透明）。
 * 半角字形只使用每行前 8 字节。无此字形返回 NULL。 */
const uint8_t *ttf_glyph_cov(uint32_t cp);

/* 字形单元宽度：8 / 16；无此字形返回 0。 */
int ttf_width(uint32_t cp);

#endif
