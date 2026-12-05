/* WinUI 3 控件库 Gallery —— MethylUI 3 全部控件演示。 */
#include "methylui/mui.h"
#include "syscall.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include <stdint.h>

#define WIN_W 980
#define WIN_H 680
#define NAV_W 240
#define CW (WIN_W - NAV_W)

static struct mui_context g_ctx;
static struct mui_widget  g_root;
static struct mui_navigationview g_nav;

static struct mui_widget g_page[5];
static int g_page_index;

/* 覆盖层 */
static struct mui_contentdialog g_dialog;
static struct mui_teachingtip   g_tip;
static struct mui_menuflyout    g_menu;

/* 页面 0 */
static struct mui_button   g_p0_std, g_p0_acc, g_p0_sub, g_p0_link;
static struct mui_checkbox g_cb1, g_cb2, g_cb3;
static struct mui_radio    g_rb1, g_rb2;
static struct mui_toggle   g_tg;

/* 页面 1 */
static struct mui_textbox   g_tb_std, g_tb_pwd, g_tb_ph;
static struct mui_combobox  g_combo;
static struct mui_slider    g_slider;

/* 页面 2 */
static struct mui_tabview    g_tabs;
static struct mui_treeview   g_tree;
static struct mui_breadcrumb g_crumb;
static struct mui_listview   g_list;

/* 页面 3 */
static struct mui_progress g_pb1, g_pb2, g_pb3, g_ring;
static struct mui_infobar  g_info[4];
static struct mui_button   g_btn_dialog, g_btn_tip;

/* 页面 4 */
static struct mui_commandbar g_cmd;
static struct mui_button     g_btn_menu;
static struct mui_settingcard g_settingcard;
static struct mui_expander    g_expander;

static char g_last_action[128] = "操作状态会显示在这里";

/* ---------------- 树模型 ---------------- */
struct tree_model {
    const char *text;
    int depth;
    int parent;
    int icon;
    int has_children;
    int expanded;
};
static struct tree_model g_model[] = {
    { "HeliumOS", 0, -1, MUI_ICON_FOLDER, 1, 1 },
    { "kernel",   1,  0, MUI_ICON_FOLDER, 1, 1 },
    { "kmain.c",  2,  1, MUI_ICON_FILE,   0, 0 },
    { "task.c",   2,  1, MUI_ICON_FILE,   0, 0 },
    { "user",     1,  0, MUI_ICON_FOLDER, 1, 0 },
    { "settings", 2,  4, MUI_ICON_FILE,   0, 0 },
    { "methylui", 2,  4, MUI_ICON_FILE,   0, 0 },
    { "README",   1,  0, MUI_ICON_FILE,   0, 0 },
};
#define MODEL_COUNT ((int)(sizeof(g_model) / sizeof(g_model[0])))

static int model_visible(int i) {
    int p = g_model[i].parent;
    while (p >= 0) {
        if (!g_model[p].expanded) return 0;
        p = g_model[p].parent;
    }
    return 1;
}

static void tree_rebuild(void) {
    mui_treeview_clear(&g_tree);
    for (int i = 0; i < MODEL_COUNT; i++) {
        if (!model_visible(i)) continue;
        mui_treeview_add(&g_tree, g_model[i].depth, g_model[i].icon,
                         g_model[i].text, g_model[i].has_children,
                         g_model[i].expanded, i);
    }
}

/* ---------------- 页面切换 ---------------- */
static void set_page(int p) {
    if (p < 0 || p > 4) return;
    g_page_index = p;
    for (int i = 0; i < 5; i++) {
        g_page[i].visible = (i == p);
        g_page[i].dirty = 1;
    }
    g_root.dirty = 1;
}

static void on_nav(struct mui_navigationview *nv, int index) {
    (void)nv;
    set_page(index);
}

/* ---------------- 覆盖层 ---------------- */
static int ov_active(void *p) {
    (void)p;
    return g_dialog.active || g_tip.active || g_menu.active;
}

static int ov_paint(void *p, struct mui_surface *s, int cw, int ch) {
    (void)p;
    if (g_dialog.active) mui_contentdialog_paint(&g_dialog, s, cw, ch);
    if (g_tip.active) mui_teachingtip_paint(&g_tip, s);
    if (g_menu.active) mui_menuflyout_paint(&g_menu, s);
    return 1;
}

static void finish_dialog(void) {
    if (g_dialog.result == 1) {
        snprintf(g_last_action, sizeof(g_last_action),
                 "ContentDialog 返回：%s",
                 mui_contentdialog_text(&g_dialog)[0]
                 ? mui_contentdialog_text(&g_dialog) : "(空)");
    } else {
        snprintf(g_last_action, sizeof(g_last_action), "ContentDialog 已取消");
    }
    mui_infobar_set(&g_info[0], MUI_INFO_SUCCESS, "对话框结果",
                    g_last_action);
    g_page[3].dirty = 1;
}

static int ov_dispatch(void *p, struct wm_event *ev) {
    (void)p;
    if (g_dialog.active) {
        mui_contentdialog_dispatch(&g_dialog, ev);
        if (!g_dialog.active) finish_dialog();
        return 1;
    }
    if (g_tip.active) {
        mui_teachingtip_dispatch(&g_tip, ev);
        return 1;
    }
    if (g_menu.active) {
        mui_menuflyout_dispatch(&g_menu, ev);
        return 1;
    }
    return 0;
}

/* ---------------- 事件 ---------------- */
static void mark_action(const char *text) {
    strncpy(g_last_action, text, sizeof(g_last_action) - 1);
    g_last_action[sizeof(g_last_action) - 1] = 0;
    g_page[g_page_index].dirty = 1;
}

static void on_std(struct mui_button *b) { (void)b; mark_action("标准按钮被点击"); }
static void on_acc(struct mui_button *b) { (void)b; mark_action("强调按钮被点击"); }
static void on_sub(struct mui_button *b) { (void)b; mark_action("细微按钮被点击"); }
static void on_link(struct mui_button *b) { (void)b; mark_action("超链接按钮被点击"); }

static void on_cb(struct mui_checkbox *c) {
    char b[96];
    snprintf(b, sizeof(b), "复选框「%s」=%s", c->text,
             c->checked ? "选中" : "未选中");
    mark_action(b);
}

static void on_rb(struct mui_radio *r) {
    g_rb1.checked = (r == &g_rb1);
    g_rb2.checked = (r == &g_rb2);
    g_rb1.base.dirty = 1;
    g_rb2.base.dirty = 1;
    mark_action(r == &g_rb1 ? "单选项 A" : "单选项 B");
}

static void on_tg(struct mui_toggle *t) {
    char b[96];
    snprintf(b, sizeof(b), "开关状态：%s", t->on ? "开" : "关");
    mark_action(b);
}

static void on_tab(struct mui_tabview *tv, int index) {
    (void)tv;
    char b[80];
    snprintf(b, sizeof(b), "TabView 切换到第 %d 页", index + 1);
    mark_action(b);
    g_page[2].dirty = 1;
}

static void on_tree_sel(struct mui_treeview *tv, int index) {
    if (index >= 0 && index < tv->count) {
        char b[96];
        snprintf(b, sizeof(b), "TreeView 选中：%s",
                 tv->nodes[index].text);
        mark_action(b);
    }
}

static void on_tree_toggle(struct mui_treeview *tv, int index) {
    if (index >= 0 && index < tv->count) {
        int mi = tv->nodes[index].payload;
        if (mi >= 0 && mi < MODEL_COUNT) {
            g_model[mi].expanded = !g_model[mi].expanded;
            tree_rebuild();
        }
    }
    g_page[2].dirty = 1;
}

static void on_list_sel(struct mui_listview *lv, int index) {
    if (index >= 0 && index < lv->count) {
        char b[96];
        snprintf(b, sizeof(b), "ListView 选中：%s", lv->items[index].title);
        mark_action(b);
    }
}

static void on_crumb(struct mui_breadcrumb *bc, int index) {
    char b[96];
    snprintf(b, sizeof(b), "Breadcrumb 第 %d 段：%s", index + 1,
             bc->items[index]);
    mark_action(b);
}

static void on_dialog_btn(struct mui_button *b) {
    (void)b;
    mui_contentdialog_open(&g_dialog, "重命名文件",
                           "这是 WinUI 3 ContentDialog：请输入新名称。",
                           "确定", "取消", 0);
}

static void on_tip_btn(struct mui_button *b) {
    (void)b;
    mui_teachingtip_open(&g_tip, 360, 120, MUI_ICON_INFO,
                         "教学提示",
                         "TeachingTip 可以指向新功能；按 Esc 或点击空白关闭。");
}

static void on_menu_btn(struct mui_button *b) {
    (void)b;
    mui_menuflyout_open(&g_menu, 380, 170);
}

static void on_command(struct mui_commandbar *cb, int index) {
    static const char *names[] = { "新建", "刷新", "删除", "设置" };
    char b[96];
    snprintf(b, sizeof(b), "CommandBar 命令：%s",
             index >= 0 && index < 4 ? names[index] : "?");
    mark_action(b);
    if (index == 3) mui_menuflyout_open(&g_menu, 380, 170);
}

static void on_menu_select(struct mui_menuflyout *mf, int index) {
    char b[96];
    snprintf(b, sizeof(b), "MenuFlyout 选择：%s", mf->labels[index]);
    mark_action(b);
}

/* ---------------- 页面绘制 ---------------- */
static void section(struct mui_surface *s, int x, int y, int w, int h,
                    const char *title) {
    mui_card(s, x, y, w, h, MUI3_COL_CARD);
    mui_text(s, x + 16, y + 12, title, MUI3_COL_TEXT, MUI3_COL_CARD);
}

static void draw_title(struct mui_widget *w, struct mui_surface *s,
                       int ax, int ay, const char *title, const char *sub) {
    (void)w;
    mui_draw_text_2x(s, ax + 32, ay + 24, title, MUI3_COL_TEXT, MUI3_COL_BG);
    mui_draw_text_clip(s, ax + 32, ay + 58, CW - 64, sub, MUI3_COL_TEXT3,
                       MUI3_COL_BG);
}

static void page0_paint(struct mui_widget *w, struct mui_surface *s,
                        int ax, int ay) {
    mui_fill(s, ax, ay, w->w, w->h, MUI3_COL_BG);
    draw_title(w, s, ax, ay, "按钮与基础控件",
               "Button / CheckBox / RadioButton / ToggleSwitch。");
    section(s, ax + 32, ay + 96, w->w - 64, 96, "按钮");
    section(s, ax + 32, ay + 212, w->w - 64, 190, "选择控件");
    mui_draw_text_clip(s, ax + 32, ay + 420, w->w - 64, g_last_action,
                       MUI3_COL_ACCENT, MUI3_COL_BG);
}

static void page1_paint(struct mui_widget *w, struct mui_surface *s,
                        int ax, int ay) {
    mui_fill(s, ax, ay, w->w, w->h, MUI3_COL_BG);
    draw_title(w, s, ax, ay, "输入控件",
               "TextBox / PasswordBox / ComboBox / Slider。");
    section(s, ax + 32, ay + 96, w->w - 64, 150, "文本与下拉");
    section(s, ax + 32, ay + 262, w->w - 64, 150, "滑块");
    mui_draw_text_clip(s, ax + 32, ay + 430, w->w - 64, g_last_action,
                       MUI3_COL_ACCENT, MUI3_COL_BG);
}

static void page2_paint(struct mui_widget *w, struct mui_surface *s,
                        int ax, int ay) {
    mui_fill(s, ax, ay, w->w, w->h, MUI3_COL_BG);
    draw_title(w, s, ax, ay, "集合与导航",
               "TabView / TreeView / BreadcrumbBar / ListView。");
    section(s, ax + 32, ay + 136, w->w - 64, 120, "TabView 内容");
    const char *desc = g_tabs.sel == 0 ? "第一个标签页：基础控件" :
                       g_tabs.sel == 1 ? "第二个标签页：集合视图" :
                                         "第三个标签页：浮出层与对话框";
    mui_draw_text_clip(s, ax + 52, ay + 176, w->w - 120, desc,
                       MUI3_COL_TEXT2, MUI3_COL_CARD);
    mui_draw_text_clip(s, ax + 52, ay + 204, w->w - 120,
                       "TabView 的选中项使用底部强调色指示条。",
                       MUI3_COL_TEXT3, MUI3_COL_CARD);
    mui_draw_text_clip(s, ax + 32, ay + 440, w->w - 64, g_last_action,
                       MUI3_COL_ACCENT, MUI3_COL_BG);
}

static void page3_paint(struct mui_widget *w, struct mui_surface *s,
                        int ax, int ay) {
    mui_fill(s, ax, ay, w->w, w->h, MUI3_COL_BG);
    draw_title(w, s, ax, ay, "状态与通知",
               "ProgressBar / ProgressRing / InfoBar / InfoBadge / TeachingTip。");
    section(s, ax + 32, ay + 96, 520, 150, "进度");
    mui_draw_text_clip(s, ax + 52, ay + 128, 480, "ProgressBar 25%",
                       MUI3_COL_TEXT3, MUI3_COL_CARD);
    mui_draw_text_clip(s, ax + 52, ay + 176, 480, "ProgressBar 70%",
                       MUI3_COL_TEXT3, MUI3_COL_CARD);
    mui_draw_text_clip(s, ax + 52, ay + 216, 480, "ProgressBar 100%",
                       MUI3_COL_TEXT3, MUI3_COL_CARD);
    section(s, ax + 568, ay + 96, w->w - 600, 150, "ProgressRing");
    /* InfoBadge（右上角） */
    mui_draw_text_clip(s, ax + w->w - 190, ay + 28, 90, "InfoBadge",
                       MUI3_COL_TEXT3, MUI3_COL_BG);
    mui_draw_rrect(s, ax + w->w - 94, ay + 24, 28, 20, 10, MUI3_COL_ACCENT);
    mui_text(s, ax + w->w - 86, ay + 26, "3", MUI3_COL_ACCENT_FG,
             MUI3_COL_ACCENT);
    mui_draw_text_clip(s, ax + 32, ay + 548, w->w - 64, g_last_action,
                       MUI3_COL_ACCENT, MUI3_COL_BG);
}

static void page4_paint(struct mui_widget *w, struct mui_surface *s,
                        int ax, int ay) {
    mui_fill(s, ax, ay, w->w, w->h, MUI3_COL_BG);
    draw_title(w, s, ax, ay, "命令与浮出层",
               "CommandBar / MenuFlyout / ContentDialog / TeachingTip。");
    section(s, ax + 32, ay + 150, w->w - 64, 180, "浮出层");
    mui_draw_text_clip(s, ax + 52, ay + 190, w->w - 120,
                       "浮出层由窗口覆盖层统一绘制，输入优先派发给浮出层。",
                       MUI3_COL_TEXT2, MUI3_COL_CARD);
    mui_draw_text_clip(s, ax + 52, ay + 216, w->w - 120,
                       "MenuFlyout 支持悬停高亮、点击回调与 Esc 关闭。",
                       MUI3_COL_TEXT3, MUI3_COL_CARD);
    mui_draw_text_clip(s, ax + 32, ay + 360, w->w - 64, g_last_action,
                       MUI3_COL_ACCENT, MUI3_COL_BG);
}

static void root_key(struct mui_widget *w, int key) {
    (void)w;
    if (key == 27) g_ctx.close_requested = 1;
}

int main(void) {
    char shm[24], evname[24];
    snprintf(shm, sizeof(shm), "gallery-%d", proc_getpid());
    snprintf(evname, sizeof(evname), "gallery-ev-%d", proc_getpid());
    if (mui_context_init(&g_ctx, "WinUI 3 控件库", shm, evname,
                         WIN_W, WIN_H, 800, 560, 0, 0) < 0) {
        const char *msg = "gallery: init failed\n";
        sys_write(2, msg, strlen(msg));
        return 1;
    }

    mui_widget_init(&g_root, 0, 0, WIN_W, WIN_H);
    g_root.on_key = root_key;
    g_ctx.root = &g_root;
    g_ctx.overlay = &g_dialog;
    g_ctx.overlay_active = ov_active;
    g_ctx.overlay_paint = ov_paint;
    g_ctx.overlay_dispatch = ov_dispatch;

    mui_navigationview_init(&g_nav, 0, 0, NAV_W, WIN_H, "控件库");
    mui_navigationview_add(&g_nav, MUI_ICON_SETTINGS, "按钮与基础控件");
    mui_navigationview_add(&g_nav, MUI_ICON_EDIT, "输入控件");
    mui_navigationview_add(&g_nav, MUI_ICON_FOLDER, "集合与导航");
    mui_navigationview_add(&g_nav, MUI_ICON_INFO, "状态与通知");
    mui_navigationview_add(&g_nav, MUI_ICON_MORE, "命令与浮出层");
    g_nav.on_select = on_nav;
    mui_widget_add_child(&g_root, &g_nav.base);

    for (int i = 0; i < 5; i++) {
        mui_widget_init(&g_page[i], NAV_W, 0, CW, WIN_H);
        g_page[i].visible = (i == 0);
        mui_widget_add_child(&g_root, &g_page[i]);
    }
    g_page[0].on_paint = page0_paint;
    g_page[1].on_paint = page1_paint;
    g_page[2].on_paint = page2_paint;
    g_page[3].on_paint = page3_paint;
    g_page[4].on_paint = page4_paint;

    /* --- 页面 0 --- */
    mui_button_init(&g_p0_std, 52, 140, 120, 32, "标准按钮",
                    MUI_BTN_STANDARD);
    g_p0_std.on_click = on_std;
    mui_widget_add_child(&g_page[0], &g_p0_std.base);

    mui_button_init(&g_p0_acc, 184, 140, 120, 32, "强调按钮",
                    MUI_BTN_ACCENT);
    g_p0_acc.icon = MUI_ICON_PLAY;
    g_p0_acc.on_click = on_acc;
    mui_widget_add_child(&g_page[0], &g_p0_acc.base);

    mui_button_init(&g_p0_sub, 316, 140, 120, 32, "细微按钮",
                    MUI_BTN_SUBTLE);
    g_p0_sub.on_click = on_sub;
    mui_widget_add_child(&g_page[0], &g_p0_sub.base);

    mui_button_init(&g_p0_link, 448, 140, 140, 32, "超链接按钮",
                    MUI_BTN_HYPERLINK);
    g_p0_link.on_click = on_link;
    mui_widget_add_child(&g_page[0], &g_p0_link.base);

    mui_checkbox_init(&g_cb1, 52, 256, 240, "启用实时更新");
    g_cb1.checked = 1;
    g_cb1.on_change = on_cb;
    mui_widget_add_child(&g_page[0], &g_cb1.base);

    mui_checkbox_init(&g_cb2, 52, 296, 240, "启动时恢复窗口");
    g_cb2.on_change = on_cb;
    mui_widget_add_child(&g_page[0], &g_cb2.base);

    mui_checkbox_init(&g_cb3, 52, 336, 240, "显示扩展信息");
    g_cb3.on_change = on_cb;
    mui_widget_add_child(&g_page[0], &g_cb3.base);

    mui_radio_init(&g_rb1, 320, 256, 220, "单选项 A（默认）");
    g_rb1.checked = 1;
    g_rb1.on_change = on_rb;
    mui_widget_add_child(&g_page[0], &g_rb1.base);

    mui_radio_init(&g_rb2, 320, 296, 220, "单选项 B");
    g_rb2.on_change = on_rb;
    mui_widget_add_child(&g_page[0], &g_rb2.base);

    mui_toggle_init(&g_tg, 320, 336, 240, "ToggleSwitch");
    g_tg.on = 1;
    g_tg.on_change = on_tg;
    mui_widget_add_child(&g_page[0], &g_tg.base);

    /* --- 页面 1 --- */
    mui_textbox_init(&g_tb_std, 52, 140, 300);
    mui_textbox_set_text(&g_tb_std, "WinUI 3 TextBox");
    mui_widget_add_child(&g_page[1], &g_tb_std.base);

    mui_textbox_init(&g_tb_pwd, 370, 140, 300);
    mui_textbox_set_password(&g_tb_pwd, 1);
    mui_textbox_set_placeholder(&g_tb_pwd, "PasswordBox（输入密码）");
    mui_widget_add_child(&g_page[1], &g_tb_pwd.base);

    mui_textbox_init(&g_tb_ph, 52, 186, 300);
    mui_textbox_set_placeholder(&g_tb_ph, "带占位符的 TextBox");
    mui_widget_add_child(&g_page[1], &g_tb_ph.base);

    mui_slider_init(&g_slider, 52, 310, 600, 0, 100, 45);
    mui_widget_add_child(&g_page[1], &g_slider.base);

    mui_combobox_init(&g_combo, 370, 186, 300);
    mui_combobox_add_item(&g_combo, "跟随系统主题");
    mui_combobox_add_item(&g_combo, "浅色");
    mui_combobox_add_item(&g_combo, "深色");
    mui_combobox_add_item(&g_combo, "高对比度");
    /* 下拉框最后添加，展开时绘制在其他控件之上 */
    mui_widget_add_child(&g_page[1], &g_combo.base);

    /* --- 页面 2 --- */
    mui_tabview_init(&g_tabs, 32, 96, CW - 64);
    mui_tabview_add(&g_tabs, "基础控件");
    mui_tabview_add(&g_tabs, "集合视图");
    mui_tabview_add(&g_tabs, "浮出层");
    g_tabs.on_select = on_tab;
    mui_widget_add_child(&g_page[2], &g_tabs.base);

    mui_breadcrumb_init(&g_crumb, 480, 276, 430);
    mui_breadcrumb_add(&g_crumb, "主页");
    mui_breadcrumb_add(&g_crumb, "文档");
    mui_breadcrumb_add(&g_crumb, "MethylUI");
    g_crumb.on_select = on_crumb;
    mui_widget_add_child(&g_page[2], &g_crumb.base);

    mui_treeview_init(&g_tree, 32, 276, 420, 284);
    g_tree.on_select = on_tree_sel;
    g_tree.on_toggle = on_tree_toggle;
    tree_rebuild();
    mui_widget_add_child(&g_page[2], &g_tree.base);

    mui_listview_init(&g_list, 480, 316, 430, 200, 50);
    mui_listview_add(&g_list, MUI_ICON_FOLDER, "Projects", "12 个项目",
                     "同步");
    mui_listview_add(&g_list, MUI_ICON_FILE, "README.md", "2 KB", "本地");
    mui_listview_add(&g_list, MUI_ICON_DISK, "系统盘", "64 MB", "FAT32");
    mui_listview_add(&g_list, MUI_ICON_GLOBE, "网络", "已连接", "WPA2");
    g_list.on_select = on_list_sel;
    mui_widget_add_child(&g_page[2], &g_list.base);

    /* --- 页面 3 --- */
    mui_progress_init(&g_pb1, 52, 150, 480, 8, 0);
    mui_progress_set(&g_pb1, 25);
    mui_widget_add_child(&g_page[3], &g_pb1.base);

    mui_progress_init(&g_pb2, 52, 196, 480, 8, 0);
    mui_progress_set(&g_pb2, 70);
    mui_widget_add_child(&g_page[3], &g_pb2.base);

    mui_progress_init(&g_pb3, 52, 242, 480, 8, 0);
    mui_progress_set(&g_pb3, 100);
    mui_widget_add_child(&g_page[3], &g_pb3.base);

    mui_progress_init(&g_ring, 596, 120, 100, 100, 1);
    mui_progress_set(&g_ring, 62);
    mui_widget_add_child(&g_page[3], &g_ring.base);

    for (int i = 0; i < 4; i++) {
        mui_infobar_init(&g_info[i], 32, 274 + i * 62, CW - 64, 56);
        const char *titles[4] = { "信息", "成功", "警告", "错误" };
        const char *msgs[4] = {
            "这是 InfoBar 信息消息。",
            "操作已成功完成。",
            "磁盘空间不足，请清理。",
            "无法连接到服务器。",
        };
        mui_infobar_set(&g_info[i], i, titles[i], msgs[i]);
        mui_widget_add_child(&g_page[3], &g_info[i].base);
    }

    mui_button_init(&g_btn_dialog, 32, 530, 150, 32, "打开内容对话框",
                    MUI_BTN_ACCENT);
    g_btn_dialog.on_click = on_dialog_btn;
    mui_widget_add_child(&g_page[3], &g_btn_dialog.base);

    mui_button_init(&g_btn_tip, 194, 530, 130, 32, "显示教学提示",
                    MUI_BTN_STANDARD);
    g_btn_tip.on_click = on_tip_btn;
    mui_widget_add_child(&g_page[3], &g_btn_tip.base);

    /* --- 页面 4 --- */
    mui_commandbar_init(&g_cmd, 32, 96, CW - 64, 44);
    mui_commandbar_add(&g_cmd, MUI_ICON_ADD, "新建");
    mui_commandbar_add(&g_cmd, MUI_ICON_REFRESH, "刷新");
    mui_commandbar_add(&g_cmd, MUI_ICON_DELETE, "删除");
    mui_commandbar_add(&g_cmd, MUI_ICON_SETTINGS, "设置");
    g_cmd.on_command = on_command;
    mui_widget_add_child(&g_page[4], &g_cmd.base);

    mui_button_init(&g_btn_menu, 32, 300, 160, 32, "打开菜单浮出层",
                    MUI_BTN_ACCENT);
    g_btn_menu.on_click = on_menu_btn;
    mui_widget_add_child(&g_page[4], &g_btn_menu.base);

    mui_settingcard_init(&g_settingcard, 32, 380, CW - 64, 72,
                         MUI_ICON_SETTINGS, "SettingCard 设置卡片",
                         "WinUI 3 设置页常用的图标 + 标题 + 描述卡片。");
    mui_widget_add_child(&g_page[4], &g_settingcard.base);

    mui_expander_init(&g_expander, 32, 468, CW - 64,
                      "Expander 可展开面板（点击标题）", 40);
    mui_widget_add_child(&g_page[4], &g_expander.base);

    mui_menuflyout_init(&g_menu);
    mui_menuflyout_add(&g_menu, MUI_ICON_ADD, "新建项目");
    mui_menuflyout_add(&g_menu, MUI_ICON_FOLDER, "打开文件夹");
    mui_menuflyout_add(&g_menu, MUI_ICON_COPY, "复制链接");
    mui_menuflyout_add(&g_menu, MUI_ICON_DELETE, "删除");
    g_menu.on_select = on_menu_select;

    set_page(0);
    mui_context_run(&g_ctx);
    mui_context_destroy(&g_ctx);
    return 0;
}
