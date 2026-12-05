#ifndef METHYLUI_DRAW_H
#define METHYLUI_DRAW_H

#include "methylui/mui_surface.h"

/* WinUI3 风格绘制原语。所有函数遵守 surface 裁剪区并标记脏区。 */

unsigned int mui_blend(unsigned int a, unsigned int b, int t, int max);

void mui_draw_rrect(struct mui_surface *s, int x, int y, int w, int h,
                    int r, unsigned int rgb);
void mui_draw_rframe(struct mui_surface *s, int x, int y, int w, int h,
                     int r, unsigned int stroke, unsigned int fill);
void mui_draw_shadow(struct mui_surface *s, int x, int y, int w, int h,
                     int r, int spread);
void mui_draw_line(struct mui_surface *s, int x0, int y0, int x1, int y1,
                   unsigned int rgb);
void mui_draw_circle(struct mui_surface *s, int cx, int cy, int r,
                     unsigned int rgb);
void mui_draw_ring(struct mui_surface *s, int cx, int cy, int ro, int th,
                   unsigned int rgb);

/* 截断文本，超出 max_w 不绘制，剩余区域填充 bg。 */
int  mui_draw_text_clip(struct mui_surface *s, int x, int y, int max_w,
                        const char *str, unsigned int fg, unsigned int bg);
/* 2 倍放大文本（标题用） */
int  mui_draw_text_2x(struct mui_surface *s, int x, int y, const char *str,
                      unsigned int fg, unsigned int bg);

/* 图标（16×16 设计网格，size 支持 16/20/24，内部按整数缩放） */
enum mui_icon {
    MUI_ICON_NONE = 0,
    MUI_ICON_CHEVRON_DOWN,
    MUI_ICON_CHEVRON_RIGHT,
    MUI_ICON_CHEVRON_LEFT,
    MUI_ICON_CHEVRON_UP,
    MUI_ICON_CHECK,
    MUI_ICON_CLOSE,
    MUI_ICON_MINIMIZE,
    MUI_ICON_MAXIMIZE,
    MUI_ICON_RESTORE,
    MUI_ICON_WIFI,
    MUI_ICON_WIFI_OFF,
    MUI_ICON_LOCK,
    MUI_ICON_SETTINGS,
    MUI_ICON_SEARCH,
    MUI_ICON_ADD,
    MUI_ICON_PERSON,
    MUI_ICON_INFO,
    MUI_ICON_WARNING,
    MUI_ICON_ERROR,
    MUI_ICON_SUCCESS,
    MUI_ICON_MENU,
    MUI_ICON_MORE,
    MUI_ICON_PLAY,
    MUI_ICON_REFRESH,
    MUI_ICON_DELETE,
    MUI_ICON_FOLDER,
    MUI_ICON_FILE,
    MUI_ICON_DISK,
    MUI_ICON_GLOBE,
    MUI_ICON_DOWNLOAD,
    MUI_ICON_UPLOAD,
    MUI_ICON_EYE,
    MUI_ICON_EYE_OFF,
    MUI_ICON_VOLUME,
    MUI_ICON_BLUETOOTH,
    MUI_ICON_STAR,
    MUI_ICON_HEART,
    MUI_ICON_EDIT,
    MUI_ICON_COPY,
    MUI_ICON_HOME,
    MUI_ICON_BATTERY,
};

void mui_draw_icon(struct mui_surface *s, int x, int y, int size,
                   unsigned int rgb, int icon);

#endif
