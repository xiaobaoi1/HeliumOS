#ifndef LIBDRAW_CMD_H
#define LIBDRAW_CMD_H

/* 绘制命令列表（阶段 4）：应用把"画什么"写成命令放进共享内存，
 * WM 在自己的合成缓冲里执行，应用不再维护像素缓冲。
 *
 * 兼容策略：默认仍是 SHM 像素直通（wm_request.flags 不带 WM_FLAG_CMD），
 * 只有显式声明 CMD 模式的窗口才走这条路径。两种模式在 WM 里共用
 * redraw_region / 半透明合成，W1–W10 的不变量不受影响。
 */

#include <stdint.h>
#include "libtext/text.h"
#include "libdraw/draw.h"

#define DRAW_CMD_MAGIC   0x44434D44u   /* 'DCMD' */
#define DRAW_CMD_VERSION 1u
#define DRAW_CMD_MAX     192

#define DRAW_CMD_END      0
#define DRAW_CMD_FILL     1   /* x,y,w,h,argb */
#define DRAW_CMD_TEXT     2   /* x,y = 左上角；argb = 前景；w = bg 或 0 */
#define DRAW_CMD_GLYPH    3   /* 直接贴一个图集单元（key 指定） */

struct draw_cmd {
    uint32_t type;
    int32_t  x, y;
    int32_t  w, h;
    uint32_t argb;
    uint32_t bg;
    struct glyph_key key;   /* DRAW_CMD_GLYPH */
    char     text[24];      /* DRAW_CMD_TEXT（UTF-8，最长 23 字节） */
};

struct draw_cmd_list {
    uint32_t magic;
    uint32_t version;
    uint32_t count;
    volatile uint32_t seq;   /* 每提交一帧 +1 */
    struct draw_cmd cmds[DRAW_CMD_MAX];
};

/* 客户端 */
void draw_cmd_init(struct draw_cmd_list *list);
void draw_cmd_reset(struct draw_cmd_list *list);
void draw_cmd_fill(struct draw_cmd_list *list, int x, int y, int w, int h,
                   uint32_t argb);
void draw_cmd_text(struct draw_cmd_list *list, int x, int y, const char *utf8,
                   uint32_t argb, uint32_t bg);
void draw_cmd_glyph(struct draw_cmd_list *list, const struct glyph_key *key,
                    int x, int y, uint32_t argb);
void draw_cmd_submit(struct draw_cmd_list *list);

/* 执行端（WM）：把命令画到 target 上，返回执行的命令数（<0 表示格式错） */
int draw_cmd_execute(const struct draw_cmd_list *list, struct draw_target *t,
                     int ox, int oy);

#endif /* LIBDRAW_CMD_H */
