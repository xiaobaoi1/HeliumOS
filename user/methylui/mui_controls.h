#ifndef METHYLUI_CONTROLS_H
#define METHYLUI_CONTROLS_H

#include "methylui/mui_widget.h"
#include "methylui/mui_theme.h"
#include "methylui/mui_draw.h"
#include "methylui/mui_textbox.h"

/* ============================================================
 * WinUI3 基础控件（v3）
 * ============================================================ */

enum mui_button_style {
    MUI_BTN_STANDARD = 0,
    MUI_BTN_ACCENT,
    MUI_BTN_SUBTLE,
    MUI_BTN_HYPERLINK,
};

struct mui_button {
    struct mui_widget base;
    char text[64];
    int  style;
    int  icon;
    int  large;
    void (*on_click)(struct mui_button *b);
};

void mui_button_init(struct mui_button *b, int x, int y, int w, int h,
                     const char *text, int style);
void mui_button_set_text(struct mui_button *b, const char *text);

/* 复选框 */
struct mui_checkbox {
    struct mui_widget base;
    char text[64];
    int  checked;
    void (*on_change)(struct mui_checkbox *c);
};
void mui_checkbox_init(struct mui_checkbox *c, int x, int y, int w,
                       const char *text);
void mui_checkbox_set_checked(struct mui_checkbox *c, int checked);

/* 单选框 */
struct mui_radio {
    struct mui_widget base;
    char text[64];
    int  checked;
    void (*on_change)(struct mui_radio *r);
};
void mui_radio_init(struct mui_radio *r, int x, int y, int w,
                    const char *text);
void mui_radio_set_checked(struct mui_radio *r, int checked);

/* 开关 */
struct mui_toggle {
    struct mui_widget base;
    char text[64];
    int  on;
    void (*on_change)(struct mui_toggle *t);
};
void mui_toggle_init(struct mui_toggle *t, int x, int y, int w,
                     const char *text);
void mui_toggle_set(struct mui_toggle *t, int on);

/* 滑块 */
struct mui_slider {
    struct mui_widget base;
    int min, max, value;
    void (*on_change)(struct mui_slider *s);
};
void mui_slider_init(struct mui_slider *s, int x, int y, int w,
                     int min, int max, int value);
void mui_slider_set_value(struct mui_slider *s, int value);

/* 进度条 / 进度环 */
struct mui_progress {
    struct mui_widget base;
    int value;          /* 0..100 */
    int indeterminate;
    int ring;
};
void mui_progress_init(struct mui_progress *p, int x, int y, int w, int h,
                       int ring);
void mui_progress_set(struct mui_progress *p, int value);

/* 下拉框（展开时控件高度临时增大，请把它作为最后一个子控件） */
struct mui_combobox {
    struct mui_widget base;
    char items[12][48];
    int  count;
    int  sel;
    int  open;
    int  closed_h;
    void (*on_change)(struct mui_combobox *cb);
};
void mui_combobox_init(struct mui_combobox *cb, int x, int y, int w);
void mui_combobox_add_item(struct mui_combobox *cb, const char *text);
void mui_combobox_set_sel(struct mui_combobox *cb, int sel);

/* InfoBar */
#define MUI_INFO_INFO    0
#define MUI_INFO_SUCCESS 1
#define MUI_INFO_WARNING 2
#define MUI_INFO_ERROR   3

struct mui_infobar {
    struct mui_widget base;
    char title[64];
    char message[160];
    int  severity;
    int  open;
};
void mui_infobar_init(struct mui_infobar *ib, int x, int y, int w, int h);
void mui_infobar_set(struct mui_infobar *ib, int severity,
                     const char *title, const char *message);

/* 可展开面板 */
struct mui_expander {
    struct mui_widget base;
    char title[64];
    int  expanded;
    int  content_h;
    void (*on_toggle)(struct mui_expander *e);
};
void mui_expander_init(struct mui_expander *e, int x, int y, int w,
                       const char *title, int content_h);
void mui_expander_set_expanded(struct mui_expander *e, int on);

/* 设置卡片：icon + 标题 + 描述；右侧控件由调用方作为子控件添加 */
struct mui_settingcard {
    struct mui_widget base;
    char title[64];
    char desc[128];
    int  icon;
};
void mui_settingcard_init(struct mui_settingcard *sc, int x, int y, int w,
                          int h, int icon, const char *title,
                          const char *desc);

/* 面包屑导航 */
struct mui_breadcrumb {
    struct mui_widget base;
    char items[8][40];
    int  count;
    int  current;
    void (*on_select)(struct mui_breadcrumb *bc, int index);
};
void mui_breadcrumb_init(struct mui_breadcrumb *bc, int x, int y, int w);
void mui_breadcrumb_add(struct mui_breadcrumb *bc, const char *text);

/* 命令栏 */
struct mui_commandbar {
    struct mui_widget base;
    char labels[6][32];
    int  icons[6];
    int  count;
    int  hover;
    void (*on_command)(struct mui_commandbar *cb, int index);
};
void mui_commandbar_init(struct mui_commandbar *cb, int x, int y, int w, int h);
void mui_commandbar_add(struct mui_commandbar *cb, int icon, const char *label);

#endif
