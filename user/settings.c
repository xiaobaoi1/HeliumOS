/* 设置 —— WinUI 3 风格，仅保留“个性化”页面。 */
#include "methylui/mui.h"
#include "syscall.h"
#include "stdio.h"
#include "string.h"
#include <stdint.h>

#define WIN_W 900
#define WIN_H 620
#define NAV_W 240

static struct mui_context g_ctx;
static struct mui_widget  g_root;
static struct mui_navigationview g_nav;
static struct mui_infobar g_info;
static struct mui_radio   g_radio_dark;
static struct mui_radio   g_radio_light;
static struct mui_toggle  g_toggle_transparency;
static struct mui_toggle  g_toggle_anim;

static const unsigned int g_accents[5] = {
    0x4CC2FF, 0x8B7CF6, 0xEF6EB8, 0x6CCB5F, 0xFCE100,
};
static const char *g_accent_names[5] = {
    "蓝色", "紫色", "粉色", "绿色", "黄色",
};
static int g_accent_sel;

static void set_info(const char *title, const char *msg) {
    mui_infobar_set(&g_info, MUI_INFO_SUCCESS, title, msg);
    g_info.base.visible = 1;
    g_root.dirty = 1;
}

static void on_theme_dark(struct mui_radio *r) {
    (void)r;
    g_radio_dark.checked = 1;
    g_radio_light.checked = 0;
    g_radio_dark.base.dirty = 1;
    g_radio_light.base.dirty = 1;
    set_info("已应用深色主题", "窗口、任务栏与控件将使用 WinUI 3 暗色配色。");
}

static void on_transparency(struct mui_toggle *t) {
    set_info("透明效果已更新",
             t->on ? "已启用窗口与浮出层的半透明效果。"
                   : "已关闭透明效果。");
}

static void on_anim(struct mui_toggle *t) {
    set_info("动画效果已更新",
             t->on ? "已启用控件过渡与浮出层动画。"
                   : "已关闭动画效果。");
}

static void swatch_rect(int i, int *x, int *y) {
    int card_x = NAV_W + 24;
    *x = card_x + 28 + i * 52;
    *y = WIN_H - 384 + 74;   /* 强调色卡片内的色块中心 */
}

static void root_paint(struct mui_widget *w, struct mui_surface *s,
                       int ax, int ay) {
    (void)ay;
    mui_fill(s, ax, 0, w->w, w->h, MUI3_COL_BG);

    int cx = NAV_W;
    int cw = w->w - NAV_W;
    mui_draw_text_2x(s, cx + 32, 24, "个性化", MUI3_COL_TEXT,
                     MUI3_COL_BG);
    mui_draw_text_clip(s, cx + 32, 58, cw - 64,
                       "主题、强调色与桌面效果。所有设置立即作用于 WinUI 3 控件预览。",
                       MUI3_COL_TEXT3, MUI3_COL_BG);

    /* 主题卡片 */
    int card_w = cw - 48;
    mui_card(s, cx + 24, 100, card_w, 120, MUI3_COL_CARD);
    mui_draw_icon(s, cx + 40, 112, 20, MUI3_COL_ACCENT, MUI_ICON_STAR);
    mui_text(s, cx + 72, 112, "主题", MUI3_COL_TEXT, MUI3_COL_CARD);
    mui_draw_text_clip(s, cx + 40, 142, card_w - 32,
                       "选择应用与窗口的明暗模式。", MUI3_COL_TEXT3,
                       MUI3_COL_CARD);

    /* 强调色卡片 */
    int acc_y = WIN_H - 384;
    mui_card(s, cx + 24, acc_y, card_w, 140, MUI3_COL_CARD);
    mui_draw_icon(s, cx + 40, acc_y + 12, 20, MUI3_COL_ACCENT,
                  MUI_ICON_HEART);
    mui_text(s, cx + 72, acc_y + 12, "强调色", MUI3_COL_TEXT,
             MUI3_COL_CARD);
    mui_draw_text_clip(s, cx + 40, acc_y + 42, card_w - 32,
                       "用于按钮、选中指示与焦点框。", MUI3_COL_TEXT3,
                       MUI3_COL_CARD);

    for (int i = 0; i < 5; i++) {
        int x, y;
        swatch_rect(i, &x, &y);
        mui_draw_circle(s, x, y, 16, g_accents[i]);
        if (i == g_accent_sel) {
            mui_draw_ring(s, x, y, 18, 2, 0xFFFFFF);
            mui_draw_icon(s, x - 8, y - 8, 16, 0x002B36, MUI_ICON_CHECK);
        }
    }

    /* 强调色预览按钮 */
    int px = cx + 24 + card_w - 190;
    int py = acc_y + 66;
    mui_draw_rrect(s, px, py, 160, 36, MUI3_RADIUS_SM,
                   g_accents[g_accent_sel]);
    const char *plabel = "示例强调按钮";
    mui_text(s, px + (160 - mui_text_width(plabel)) / 2,
             py + (36 - MUI_FONT_H) / 2, plabel, 0x002B36,
             g_accents[g_accent_sel]);

    /* 效果卡片 */
    int eff_y = 392;
    mui_card(s, cx + 24, eff_y, card_w, 100, MUI3_COL_CARD);
    mui_draw_icon(s, cx + 40, eff_y + 12, 20, MUI3_COL_ACCENT,
                  MUI_ICON_SETTINGS);
    mui_text(s, cx + 72, eff_y + 12, "效果", MUI3_COL_TEXT,
             MUI3_COL_CARD);
    mui_draw_text_clip(s, cx + 40, eff_y + 42, card_w - 32,
                       "控制窗口材质的透明与控件动画。", MUI3_COL_TEXT3,
                       MUI3_COL_CARD);
}

static void root_mouse_up(struct mui_widget *w, int x, int y, int btn) {
    (void)w;
    if (!(btn & 1)) return;
    for (int i = 0; i < 5; i++) {
        int sx, sy;
        swatch_rect(i, &sx, &sy);
        if (x >= sx - 20 && x <= sx + 20 &&
            y >= sy - 20 && y <= sy + 20) {
            g_accent_sel = i;
            char msg[96];
            snprintf(msg, sizeof(msg), "已应用%s强调色。", g_accent_names[i]);
            set_info("强调色已更新", msg);
            return;
        }
    }
}

int main(void) {
    char shm[24], evname[24];
    snprintf(shm, sizeof(shm), "settings-%d", proc_getpid());
    snprintf(evname, sizeof(evname), "settings-ev-%d", proc_getpid());
    if (mui_context_init(&g_ctx, "设置", shm, evname,
                         WIN_W, WIN_H, WIN_W, WIN_H, WIN_W, WIN_H) < 0) {
        const char *msg = "settings: init failed\n";
        sys_write(2, msg, strlen(msg));
        return 1;
    }

    mui_widget_init(&g_root, 0, 0, WIN_W, WIN_H);
    g_root.on_paint = root_paint;
    g_root.on_mouse_up = root_mouse_up;
    g_ctx.root = &g_root;

    mui_navigationview_init(&g_nav, 0, 0, NAV_W, WIN_H, "设置");
    mui_navigationview_add(&g_nav, MUI_ICON_STAR, "个性化");
    mui_widget_add_child(&g_root, &g_nav.base);

    mui_radio_init(&g_radio_dark, NAV_W + 40, 168, 140, "深色");
    g_radio_dark.checked = 1;
    g_radio_dark.on_change = on_theme_dark;
    mui_widget_add_child(&g_root, &g_radio_dark.base);

    mui_radio_init(&g_radio_light, NAV_W + 196, 168, 160, "浅色");
    g_radio_light.base.disabled = 1;
    mui_widget_add_child(&g_root, &g_radio_light.base);

    mui_toggle_init(&g_toggle_transparency, NAV_W + 40, 440, 260,
                    "透明效果");
    g_toggle_transparency.on = 1;
    g_toggle_transparency.on_change = on_transparency;
    mui_widget_add_child(&g_root, &g_toggle_transparency.base);

    mui_toggle_init(&g_toggle_anim, NAV_W + 340, 440, 240, "动画效果");
    g_toggle_anim.on = 1;
    g_toggle_anim.on_change = on_anim;
    mui_widget_add_child(&g_root, &g_toggle_anim.base);

    mui_infobar_init(&g_info, NAV_W + 24, WIN_H - 104, WIN_W - NAV_W - 48,
                     56);
    mui_infobar_set(&g_info, MUI_INFO_INFO, "个性化设置就绪",
                    "点击强调色或切换效果可立即预览。");
    mui_widget_add_child(&g_root, &g_info.base);

    mui_context_run(&g_ctx);
    mui_context_destroy(&g_ctx);
    return 0;
}
