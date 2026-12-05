/* 设置 —— WinUI 3 风格，Wi-Fi 扫描与密码连接。 */
#include "methylui/mui.h"
#include "syscall.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include <stdint.h>

#define WIN_W 960
#define WIN_H 640
#define NAV_W 240

static struct mui_context g_ctx;
static struct mui_widget  g_root;

static struct mui_navigationview g_nav;
static struct mui_listview       g_list;
static struct mui_toggle         g_wlan_sw;
static struct mui_infobar        g_infobar;
static struct mui_button         g_btn_refresh;
static struct mui_button         g_btn_disconnect;

static struct mui_contentdialog  g_dialog;

static int g_page;
static int g_sel = -1;
static char g_sel_ssid[33];
static int g_sel_secured;
static struct wlan_status g_status;
static int g_wlan_on = 1;

static char g_user[32] = "user";
static unsigned int g_uid;

static void refresh_networks(void);
static void update_page(void);

static int wlan_errno_text(int r, char *buf, size_t cap) {
    if (r == -28) { snprintf(buf, cap, "密码错误，请重试"); return 0; }
    if (r == -2)  { snprintf(buf, cap, "找不到该网络"); return 0; }
    if (r == -29) { snprintf(buf, cap, "WLAN 已关闭"); return 0; }
    snprintf(buf, cap, "连接失败（错误 %d）", r);
    return 0;
}

static void set_info(int severity, const char *title, const char *msg) {
    mui_infobar_set(&g_infobar, severity, title, msg);
    g_infobar.base.visible = 1;
    g_root.dirty = 1;
}

static void connect_sel(const char *password) {
    if (g_sel < 0) return;
    int r = sys_wlan_connect(g_sel_ssid, password);
    char msg[128];
    if (r == 0) {
        snprintf(msg, sizeof(msg), "已连接到 %s", g_sel_ssid);
        set_info(MUI_INFO_SUCCESS, "已连接", msg);
        refresh_networks();
    } else {
        wlan_errno_text(r, msg, sizeof(msg));
        set_info(MUI_INFO_ERROR, "无法连接", msg);
    }
    g_root.dirty = 1;
}

static void dialog_finished(void) {
    if (g_dialog.result == 1)
        connect_sel(mui_contentdialog_text(&g_dialog));
}

static void on_connect(struct mui_button *b) {
    (void)b;
    if (g_sel < 0) return;
    if (g_status.connected && strcmp(g_status.ssid, g_sel_ssid) == 0) {
        set_info(MUI_INFO_INFO, "已连接",
                 "该网络已处于连接状态");
        return;
    }
    if (g_sel_secured) {
        char msg[160];
        snprintf(msg, sizeof(msg), "网络：%s    安全性：WPA2-PSK",
                 g_sel_ssid);
        mui_contentdialog_open(&g_dialog, "输入 Wi-Fi 密码", msg,
                               "连接", "取消", 1);
    } else {
        connect_sel("");
    }
}

static void on_disconnect(struct mui_button *b) {
    (void)b;
    int r = sys_wlan_disconnect();
    if (r == 0) {
        set_info(MUI_INFO_INFO, "已断开", "已断开当前 Wi-Fi 网络");
        refresh_networks();
    }
    g_root.dirty = 1;
}

static void on_refresh(struct mui_button *b) {
    (void)b;
    refresh_networks();
}

static void on_wlan_toggle(struct mui_toggle *t) {
    g_wlan_on = t->on;
    sys_wlan_set_enabled(g_wlan_on);
    if (!g_wlan_on) {
        set_info(MUI_INFO_WARNING, "WLAN 已关闭",
                 "打开 WLAN 后可扫描并连接无线网络");
        g_list.base.visible = 0;
        g_btn_disconnect.base.visible = 0;
    } else {
        g_list.base.visible = 1;
        refresh_networks();
        set_info(MUI_INFO_INFO, "WLAN 已打开", "正在扫描附近的无线网络");
    }
    g_root.dirty = 1;
}

static void on_list_select(struct mui_listview *lv, int index) {
    if (index < 0 || index >= lv->count) return;
    g_sel = index;
    strncpy(g_sel_ssid, lv->items[index].title, sizeof(g_sel_ssid) - 1);
    g_sel_ssid[sizeof(g_sel_ssid) - 1] = 0;
    g_sel_secured = (strstr(lv->items[index].subtitle, "WPA2") != NULL);
    g_btn_disconnect.base.visible =
        (g_status.connected && strcmp(g_status.ssid, g_sel_ssid) == 0);
    g_root.dirty = 1;
}

static void on_nav(struct mui_navigationview *nv, int index) {
    (void)nv;
    g_page = index;
    update_page();
}

static void update_page(void) {
    int wifi = (g_page == 0);
    g_list.base.visible = wifi && g_wlan_on;
    g_wlan_sw.base.visible = wifi;
    g_btn_refresh.base.visible = wifi;
    g_infobar.base.visible = wifi && g_infobar.open;
    g_btn_disconnect.base.visible = wifi && g_wlan_on && g_sel >= 0 &&
        g_status.connected && strcmp(g_status.ssid, g_sel_ssid) == 0;
    g_list.base.dirty = 1;
    g_wlan_sw.base.dirty = 1;
    g_btn_refresh.base.dirty = 1;
    g_btn_disconnect.base.dirty = 1;
    g_infobar.base.dirty = 1;
    g_root.dirty = 1;
}

static void refresh_networks(void) {
    struct wlan_ap_info aps[8];
    int n = sys_wlan_scan(aps, 8);
    if (n < 0) n = 0;
    sys_wlan_status(&g_status);

    char keep[33];
    strncpy(keep, g_sel_ssid, sizeof(keep) - 1);
    keep[sizeof(keep) - 1] = 0;

    mui_listview_clear(&g_list);
    int found = -1;
    for (int i = 0; i < n; i++) {
        char sub[80];
        char trail[24] = "";
        if (aps[i].connected) {
            snprintf(sub, sizeof(sub), "%s · 已连接 · %d dBm",
                     aps[i].secured ? "WPA2" : "开放", aps[i].signal);
            snprintf(trail, sizeof(trail), "已连接");
        } else {
            snprintf(sub, sizeof(sub), "%s · %d dBm · 信道 %d",
                     aps[i].secured ? "WPA2" : "开放",
                     aps[i].signal, aps[i].channel);
        }
        int icon = aps[i].secured ? MUI_ICON_LOCK : MUI_ICON_WIFI;
        int idx = mui_listview_add(&g_list, icon, aps[i].ssid, sub, trail);
        if (keep[0] && strcmp(keep, aps[i].ssid) == 0) {
            found = idx;
            g_sel_secured = aps[i].secured;
        }
    }
    g_list.sel = found;
    g_sel = found;
    if (found < 0) g_sel_ssid[0] = 0;
    update_page();
    g_root.dirty = 1;
}

static const char *page_name(int p) {
    static const char *names[] = {
        "Wi-Fi", "蓝牙", "个性化", "应用", "账户", "关于"
    };
    return (p >= 0 && p < 6) ? names[p] : "";
}

static int page_icon(int p) {
    switch (p) {
    case 0: return MUI_ICON_WIFI;
    case 1: return MUI_ICON_BLUETOOTH;
    case 2: return MUI_ICON_STAR;
    case 3: return MUI_ICON_FOLDER;
    case 4: return MUI_ICON_PERSON;
    default: return MUI_ICON_INFO;
    }
}

static void draw_page_header(struct mui_surface *s, int cx, int cw,
                             const char *sub) {
    mui_draw_text_2x(s, cx + 32, 24, page_name(g_page), MUI3_COL_TEXT,
                     MUI3_COL_BG);
    mui_draw_text_clip(s, cx + 32, 58, cw - 64, sub, MUI3_COL_TEXT3,
                       MUI3_COL_BG);
}

static void draw_placeholder(struct mui_surface *s, int cx, int cw, int ch,
                             const char *text) {
    mui_card(s, cx + 32, 100, cw - 64, 140, MUI3_COL_CARD);
    mui_draw_icon(s, cx + 52, 124, 24, MUI3_COL_ACCENT, page_icon(g_page));
    mui_text(s, cx + 88, 124, page_name(g_page), MUI3_COL_TEXT,
             MUI3_COL_CARD);
    mui_draw_text_clip(s, cx + 52, 168, cw - 120, text, MUI3_COL_TEXT2,
                       MUI3_COL_CARD);
    mui_draw_text_clip(s, cx + 52, 196, cw - 120,
                       "该页面已接入 MethylUI 3（WinUI 3）控件体系。",
                       MUI3_COL_TEXT3, MUI3_COL_CARD);
}

static void root_paint(struct mui_widget *w, struct mui_surface *s,
                       int ax, int ay) {
    mui_fill(s, ax, ay, w->w, w->h, MUI3_COL_BG);
    int cx = NAV_W;
    int cw = w->w - NAV_W;
    (void)ay;

    if (g_page == 0) {
        draw_page_header(s, cx, cw,
                         "管理无线网络、查看信号与连接状态。");
        mui_draw_text_clip(s, cx + 32, 82, cw - 64,
                           "打开 WLAN 后选择网络；安全网络需输入密码。",
                           MUI3_COL_TEXT3, MUI3_COL_BG);
        mui_draw_text_clip(s, cx + 32, 198, cw - 64,
                           "可用网络", MUI3_COL_TEXT2, MUI3_COL_BG);
        mui_draw_text_clip(s, cx + 32, 216, cw - 64,
                           "演示密码：HeliumOS-5G = helium123 · MethylLab = methyl2026",
                           MUI3_COL_TEXT3, MUI3_COL_BG);

        /* 底部详情卡片 */
        int dy = w->h - 124;
        mui_card(s, cx + 24, dy, cw - 48, 104, MUI3_COL_CARD);
        if (g_sel >= 0) {
            mui_draw_icon(s, cx + 44, dy + 20, 20,
                          g_status.connected &&
                          strcmp(g_status.ssid, g_sel_ssid) == 0
                          ? MUI3_COL_OK : MUI3_COL_ACCENT,
                          g_sel_secured ? MUI_ICON_LOCK : MUI_ICON_WIFI);
            mui_text(s, cx + 76, dy + 16, g_sel_ssid, MUI3_COL_TEXT,
                     MUI3_COL_CARD);
            char line[128];
            if (g_status.connected &&
                strcmp(g_status.ssid, g_sel_ssid) == 0) {
                unsigned ip = g_status.ip_be;
                snprintf(line, sizeof(line),
                         "已连接 · %s · IP %u.%u.%u.%u",
                         g_status.security,
                         (ip >> 24) & 0xFF, (ip >> 16) & 0xFF,
                         (ip >> 8) & 0xFF, ip & 0xFF);
            } else {
                snprintf(line, sizeof(line), "%s · 需要密码",
                         g_sel_secured ? "WPA2-PSK" : "开放网络");
            }
            mui_draw_text_clip(s, cx + 76, dy + 40, cw - 260, line,
                               MUI3_COL_TEXT3, MUI3_COL_CARD);
            mui_draw_text_clip(s, cx + 76, dy + 62, cw - 260,
                               "连接的流量仍由系统网络栈（eth0）承载。",
                               MUI3_COL_TEXT3, MUI3_COL_CARD);

            if (g_wlan_on) {
                int bx = w->w - 356, by = w->h - 96;
                mui_draw_rrect(s, bx, by, 100, 32, MUI3_RADIUS_SM,
                               MUI3_COL_ACCENT);
                const char *label = "连接";
                int tw = mui_text_width(label);
                int ix = bx + (100 - tw - 24) / 2;
                mui_draw_icon(s, ix, by + 8, 16, MUI3_COL_ACCENT_FG,
                              MUI_ICON_WIFI);
                mui_text(s, ix + 24, by + (32 - MUI_FONT_H) / 2, label,
                         MUI3_COL_ACCENT_FG, MUI3_COL_ACCENT);
            }
        } else {
            mui_draw_icon(s, cx + 44, dy + 24, 20, MUI3_COL_TEXT3,
                          MUI_ICON_WIFI);
            mui_text(s, cx + 76, dy + 20, "选择一个网络", MUI3_COL_TEXT2,
                     MUI3_COL_CARD);
            mui_draw_text_clip(s, cx + 76, dy + 46, cw - 260,
                               "从上方列表中选择 SSID，然后点击“连接”。",
                               MUI3_COL_TEXT3, MUI3_COL_CARD);
        }
    } else if (g_page == 1) {
        draw_page_header(s, cx, cw, "管理蓝牙设备与配对。");
        draw_placeholder(s, cx, cw, w->h,
                         "当前运行环境未检测到蓝牙适配器；"
                         "界面已使用 WinUI 3 控件构建。");
    } else if (g_page == 2) {
        draw_page_header(s, cx, cw, "个性化桌面、颜色与主题。");
        mui_card(s, cx + 32, 100, cw - 64, 120, MUI3_COL_CARD);
        mui_draw_icon(s, cx + 52, 120, 20, MUI3_COL_ACCENT, MUI_ICON_STAR);
        mui_text(s, cx + 84, 118, "当前主题：WinUI 3 暗色", MUI3_COL_TEXT,
                 MUI3_COL_CARD);
        mui_draw_text_clip(s, cx + 52, 152, cw - 120,
                           "强调色 #4CC2FF · 圆角 4/8/12 · Mica 分层背景",
                           MUI3_COL_TEXT2, MUI3_COL_CARD);
        mui_draw_text_clip(s, cx + 52, 178, cw - 120,
                           "MethylUI 3 已接管窗口内控件渲染。",
                           MUI3_COL_TEXT3, MUI3_COL_CARD);
    } else if (g_page == 3) {
        draw_page_header(s, cx, cw, "已安装应用与系统组件。");
        draw_placeholder(s, cx, cw, w->h,
                         "SYS:/SYSTEM/BIN 与 SYS:/APPS 中的应用会显示在这里。");
    } else if (g_page == 4) {
        draw_page_header(s, cx, cw, "账户信息与登录会话。");
        mui_card(s, cx + 32, 100, cw - 64, 130, MUI3_COL_CARD);
        mui_draw_circle(s, cx + 68, 140, 22, MUI3_COL_ACCENT);
        mui_draw_icon(s, cx + 56, 128, 24, MUI3_COL_ACCENT_FG,
                      MUI_ICON_PERSON);
        mui_text(s, cx + 104, 118, g_user, MUI3_COL_TEXT, MUI3_COL_CARD);
        char b[96];
        snprintf(b, sizeof(b), "本地账户 · UID %u · 登录会话有效", g_uid);
        mui_draw_text_clip(s, cx + 104, 144, cw - 160, b, MUI3_COL_TEXT2,
                           MUI3_COL_CARD);
        mui_draw_text_clip(s, cx + 104, 170, cw - 160,
                           "应用以当前用户身份运行，无法通过设置提权。",
                           MUI3_COL_TEXT3, MUI3_COL_CARD);
    } else {
        draw_page_header(s, cx, cw, "关于 HeliumOS 与 MethylUI。");
        mui_card(s, cx + 32, 100, cw - 64, 180, MUI3_COL_CARD);
        mui_draw_icon(s, cx + 52, 120, 24, MUI3_COL_ACCENT,
                      MUI_ICON_GLOBE);
        mui_text(s, cx + 88, 122, "HeliumOS · WinUI 3 Edition", MUI3_COL_TEXT,
                 MUI3_COL_CARD);
        mui_draw_text_clip(s, cx + 52, 160, cw - 120,
                           "版本：261205 · 内核 32-bit x86 · 多线程线程组",
                           MUI3_COL_TEXT2, MUI3_COL_CARD);
        mui_draw_text_clip(s, cx + 52, 186, cw - 120,
                           "界面：MethylUI 3（WinUI 3 控件全部本地实现）",
                           MUI3_COL_TEXT2, MUI3_COL_CARD);
        mui_draw_text_clip(s, cx + 52, 212, cw - 120,
                           "网络：rtl8139 / e1000 + 虚拟 WLAN（密码连接）",
                           MUI3_COL_TEXT2, MUI3_COL_CARD);
        mui_draw_text_clip(s, cx + 52, 238, cw - 120,
                           "开发者：xiaobaoi1, WBX110822",
                           MUI3_COL_ACCENT, MUI3_COL_CARD);
    }

}

static int ov_active(void *p) {
    (void)p;
    return g_dialog.active;
}

static int ov_paint(void *p, struct mui_surface *s, int cw, int ch) {
    (void)p;
    return mui_contentdialog_paint(&g_dialog, s, cw, ch);
}

static int ov_dispatch(void *p, struct wm_event *ev) {
    (void)p;
    if (g_dialog.active) {
        mui_contentdialog_dispatch(&g_dialog, ev);
        if (!g_dialog.active) {
            dialog_finished();
            g_root.dirty = 1;
        }
        return 1;
    }
    return 0;
}

static void root_mouse_up(struct mui_widget *w, int x, int y, int btn) {
    if (!(btn & 1)) return;
    if (g_page == 0 && g_wlan_on && g_sel >= 0 &&
        x >= w->w - 356 && x < w->w - 256 &&
        y >= w->h - 96 && y < w->h - 64)
        on_connect(NULL);
}

int main(void) {
    const char *env = getenv("USER");
    if (env && env[0]) {
        strncpy(g_user, env, sizeof(g_user) - 1);
        g_user[sizeof(g_user) - 1] = 0;
    }
    struct task_cred_info cred;
    if (getcred(&cred) == 0) g_uid = cred.uid;

    char shm[24], evname[24];
    snprintf(shm, sizeof(shm), "settings-%d", proc_getpid());
    snprintf(evname, sizeof(evname), "settings-ev-%d", proc_getpid());
    if (mui_context_init(&g_ctx, "设置", shm, evname,
                         WIN_W, WIN_H, 760, 520, 0, 0) < 0) {
        const char *msg = "settings: init failed\n";
        sys_write(2, msg, strlen(msg));
        return 1;
    }

    mui_widget_init(&g_root, 0, 0, WIN_W, WIN_H);
    g_root.on_paint = root_paint;
    g_root.on_mouse_up = root_mouse_up;
    g_ctx.root = &g_root;
    g_ctx.overlay = &g_dialog;
    g_ctx.overlay_active = ov_active;
    g_ctx.overlay_paint = ov_paint;
    g_ctx.overlay_dispatch = ov_dispatch;

    mui_navigationview_init(&g_nav, 0, 0, NAV_W, WIN_H, "设置");
    mui_navigationview_add(&g_nav, MUI_ICON_WIFI, "Wi-Fi");
    mui_navigationview_add(&g_nav, MUI_ICON_BLUETOOTH, "蓝牙");
    mui_navigationview_add(&g_nav, MUI_ICON_STAR, "个性化");
    mui_navigationview_add(&g_nav, MUI_ICON_FOLDER, "应用");
    mui_navigationview_add(&g_nav, MUI_ICON_PERSON, "账户");
    mui_navigationview_add(&g_nav, MUI_ICON_INFO, "关于");
    g_nav.on_select = on_nav;
    mui_widget_add_child(&g_root, &g_nav.base);

    mui_listview_init(&g_list, NAV_W + 24, 236, WIN_W - NAV_W - 48,
                      WIN_H - 236 - 136, 56);
    g_list.on_select = on_list_select;
    mui_widget_add_child(&g_root, &g_list.base);

    mui_toggle_init(&g_wlan_sw, NAV_W + 32, 94, WIN_W - NAV_W - 64,
                    "WLAN");
    g_wlan_sw.on = 1;
    g_wlan_sw.on_change = on_wlan_toggle;
    mui_widget_add_child(&g_root, &g_wlan_sw.base);

    mui_infobar_init(&g_infobar, NAV_W + 24, 130, WIN_W - NAV_W - 48, 60);
    g_infobar.open = 0;
    g_infobar.base.visible = 0;
    mui_widget_add_child(&g_root, &g_infobar.base);

    mui_button_init(&g_btn_refresh, WIN_W - 160, 94, 92, 28, "刷新",
                    MUI_BTN_STANDARD);
    g_btn_refresh.icon = MUI_ICON_REFRESH;
    g_btn_refresh.on_click = on_refresh;
    mui_widget_add_child(&g_root, &g_btn_refresh.base);

    mui_button_init(&g_btn_disconnect, WIN_W - 248, WIN_H - 96, 100, 32,
                    "断开连接", MUI_BTN_STANDARD);
    g_btn_disconnect.on_click = on_disconnect;
    mui_widget_add_child(&g_root, &g_btn_disconnect.base);

    g_wlan_on = sys_wlan_enabled() > 0;
    g_wlan_sw.on = g_wlan_on;
    refresh_networks();
    set_info(MUI_INFO_INFO, "WLAN 已开启", "选择网络并输入密码即可连接");
    g_btn_disconnect.base.visible = 0;
    update_page();

    mui_context_run(&g_ctx);
    mui_context_destroy(&g_ctx);
    return 0;
}
