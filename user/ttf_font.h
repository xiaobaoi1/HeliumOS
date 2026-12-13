#ifndef TTF_FONT_H
#define TTF_FONT_H

#include <stdint.h>

/* 运行时 TrueType（glyf）字体内核：只负责解析、轮廓展平与扫描线光栅化，
 * 不做缓存、不做回退（缓存与回退链在 libtext/font.c）。
 *
 * 光栅化输出是 8 位覆盖率位图（0=透明，255=不透明），行 stride 由调用方指定。
 * 两种调用形态：
 *   - LEGACY：16 行固定单元（半角 8、全角 16 宽），保持历史 UI 排版
 *   - GRAY/LCD：按 ppem 渲染，尺寸由字形墨迹与 ascent/descent 决定
 */

#define TTF_LEGACY_MODE 0
#define TTF_GRAY_MODE   1
#define TTF_LCD_MODE    2

/* 从文件系统加载（SYS:/... 路径）。成功返回 0。 */
int ttf_load(const char *path);

/* 直接从内存加载（内存需在字体生命周期内保持有效）。成功返回 0。 */
int ttf_load_memory(const uint8_t *data, uint32_t size);

int ttf_loaded(void);

/* 字符 → 字形号；无映射返回 0。 */
uint16_t ttf_gid(uint32_t cp);

/* 是否有该字符（含 .notdef 判断）。 */
int ttf_has_cp(uint32_t cp);

int ttf_upem(void);
int ttf_ascent_px(uint16_t ppem);
int ttf_descent_px(uint16_t ppem);

/* 排版度量。advance 为 16.16 定点（字体单位按 ppem 缩放）。 */
int32_t ttf_advance_16_16(uint32_t cp, uint16_t ppem);

/* kern 表（format 0）查对：返回 16.16 的额外 advance 调整。 */
int32_t ttf_kern_16_16(uint32_t left_cp, uint32_t right_cp, uint16_t ppem);

/* 光栅化一个字符。
 * mode    : TTF_LEGACY_MODE / TTF_GRAY_MODE / TTF_LCD_MODE
 * xshift4  : 水平子像素偏移（1/4 像素单位，0..3），LCD 三相位用
 * cov      : 输出缓冲区，至少 stride * 高 字节
 * stride   : 每行字节数（LEGACY 模式调用方传 16）
 * max_w/h  : 输出缓冲区能容纳的最大宽/高（防止越界）
 * out_*    : 位图宽、高、左边相对笔位偏移、位图顶相对基线偏移（向上为正）、
 *            以及 16.16 advance（无 hmtx 时按墨迹估算）
 * 返回 1 表示有可用字形（空白字形也返回 1），0 表示字体里没有该字符。 */
int ttf_render_glyph(uint32_t cp, uint16_t ppem, uint8_t mode, int xshift4,
                     uint8_t *cov, int stride, int max_w, int max_h,
                     int *out_w, int *out_h, int *out_bx, int *out_by,
                     int32_t *out_adv);

#endif
