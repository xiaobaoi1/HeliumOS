#ifndef METHYLUI_PANELS_H
#define METHYLUI_PANELS_H

#include "methylui/mui_widget.h"
#include "methylui/mui_theme.h"
#include "methylui/mui_draw.h"
#include "wm_proto.h"

/* ============================================================
 * WinUI3 导航 / 集合 / 浮层控件
 * ============================================================ */

struct mui_navitem {
    char label[40];
    int  icon;
};

struct mui_navigationview {
    struct mui_widget base;
    struct mui_navitem items[8];
    int count;
    int sel;
    int hover;
    char header[48];
    void (*on_select)(struct mui_navigationview *nv, int index);
};

void mui_navigationview_init(struct mui_navigationview *nv, int x, int y,
                             int w, int h, const char *header);
void mui_navigationview_add(struct mui_navigationview *nv, int icon,
                            const char *label);
void mui_navigationview_select(struct mui_navigationview *nv, int index);

struct mui_tab {
    char title[32];
    int  icon;
};

struct mui_tabview {
    struct mui_widget base;
    struct mui_tab tabs[8];
    int count;
    int sel;
    int hover;
    void (*on_select)(struct mui_tabview *tv, int index);
};

void mui_tabview_init(struct mui_tabview *tv, int x, int y, int w);
void mui_tabview_add(struct mui_tabview *tv, const char *title);
void mui_tabview_select(struct mui_tabview *tv, int index);

/* 列表视图：双行条目 + 图标 + 尾部说明 */
#define MUI_LV_MAX 24
struct mui_listview_item {
    char title[48];
    char subtitle[64];
    char trailing[32];
    int  icon;
    int  badge;         /* 0 = 无 */
    int  user;
};

struct mui_listview {
    struct mui_widget base;
    struct mui_listview_item items[MUI_LV_MAX];
    int count;
    int row_h;
    int sel;
    int hover;
    int top;
    void (*on_select)(struct mui_listview *lv, int index);
};

void mui_listview_init(struct mui_listview *lv, int x, int y, int w, int h,
                       int row_h);
void mui_listview_clear(struct mui_listview *lv);
int  mui_listview_add(struct mui_listview *lv, int icon, const char *title,
                      const char *subtitle, const char *trailing);
void mui_listview_select(struct mui_listview *lv, int index);

/* 树视图：调用方按可见顺序添加节点 */
#define MUI_TV_MAX 32
struct mui_treenode {
    char text[48];
    int  depth;
    int  icon;
    int  expanded;
    int  has_children;
    int  payload;
};

struct mui_treeview {
    struct mui_widget base;
    struct mui_treenode nodes[MUI_TV_MAX];
    int count;
    int row_h;
    int sel;
    int hover;
    int top;
    void (*on_select)(struct mui_treeview *tv, int index);
    void (*on_toggle)(struct mui_treeview *tv, int index);
};

void mui_treeview_init(struct mui_treeview *tv, int x, int y, int w, int h);
void mui_treeview_clear(struct mui_treeview *tv);
int  mui_treeview_add(struct mui_treeview *tv, int depth, int icon,
                      const char *text, int has_children, int expanded,
                      int payload);

/* 模态对话框（直接叠加在窗口 surface 上） */
struct mui_contentdialog {
    int active;
    int result;              /* 1 主按钮，-1 取消 */
    int x, y, w, h;
    char title[64];
    char message[224];
    char primary[32];
    char secondary[32];
    int  password;
    int  show_password;
    int  len;
    int  cw, ch;
    char input[128];
};

void mui_contentdialog_open(struct mui_contentdialog *d, const char *title,
                            const char *message, const char *primary,
                            const char *secondary, int password);
void mui_contentdialog_close(struct mui_contentdialog *d, int result);
int  mui_contentdialog_dispatch(struct mui_contentdialog *d,
                                struct wm_event *ev);
int  mui_contentdialog_paint(struct mui_contentdialog *d,
                             struct mui_surface *s, int cw, int ch);
const char *mui_contentdialog_text(struct mui_contentdialog *d);

/* 教学提示浮层 */
struct mui_teachingtip {
    int active;
    int x, y, w, h;
    char title[64];
    char body[192];
    int  icon;
};
void mui_teachingtip_open(struct mui_teachingtip *tt, int x, int y,
                          int icon, const char *title, const char *body);
void mui_teachingtip_close(struct mui_teachingtip *tt);
int  mui_teachingtip_dispatch(struct mui_teachingtip *tt,
                              struct wm_event *ev);
int  mui_teachingtip_paint(struct mui_teachingtip *tt,
                           struct mui_surface *s);

/* 菜单浮出层 */
struct mui_menuflyout {
    int active;
    int x, y, w, h;
    char labels[8][40];
    int  icons[8];
    int  count;
    int  hover;
    void (*on_select)(struct mui_menuflyout *mf, int index);
};
void mui_menuflyout_init(struct mui_menuflyout *mf);
void mui_menuflyout_add(struct mui_menuflyout *mf, int icon,
                        const char *label);
void mui_menuflyout_open(struct mui_menuflyout *mf, int x, int y);
void mui_menuflyout_close(struct mui_menuflyout *mf);
int  mui_menuflyout_dispatch(struct mui_menuflyout *mf, struct wm_event *ev);
int  mui_menuflyout_paint(struct mui_menuflyout *mf, struct mui_surface *s);

/* 通用卡片 */
void mui_card(struct mui_surface *s, int x, int y, int w, int h,
              unsigned int bg);

#endif
