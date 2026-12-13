/* 设置 —— WinUI 3 风格，仅保留“个性化”页面。 */
#include "methylui/mui.h"
#include "unicode_font.h"
#include "libtext/text.h"
#include "syscall.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include <stdint.h>

#define WIN_W 900
#define WIN_H 620
#define NAV_W 240

#define WALL_MAX 4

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

/* ---------- 壁纸 ---------- */

static char g_wall_paths[WALL_MAX][256];
static char g_wall_labels[WALL_MAX][32];
static int  g_wall_n;
static char g_wall_cfg[256];
static int  g_wall_sel;

/* 文字渲染：灰度 / ClearType、DPI。写入 %USERPROFILE%\TEXT.CFG */
static char g_text_cfg[256];
static int  g_text_lcd = 1;
static int  g_text_dpi = 96;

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

static void text_cfg_path(char *out, int sz) {
    const char *home = getenv("USERPROFILE");
    char fb[128];
    if (!home || !home[0]) {
        snprintf(fb, sizeof(fb), "SYS:\\USERS\\%s", "test");
        home = fb;
    }
    snprintf(out, sz, "%s\\TEXT.CFG", home);
}

static void text_cfg_write(void) {
    if (!g_text_cfg[0]) text_cfg_path(g_text_cfg, sizeof(g_text_cfg));
    int fd = fs_open(g_text_cfg, FS_O_WRONLY | FS_O_CREAT | FS_O_TRUNC);
    if (fd < 0) return;
    char buf[96];
    int n = snprintf(buf, sizeof(buf), "lcd=%d\ngamma=100,100,100\ndpi=%d\n",
                     g_text_lcd, g_text_dpi);
    if (n > 0) fs_write(fd, buf, (unsigned int)n);
    fs_close(fd);
}

static void text_cfg_init(void) {
    text_cfg_path(g_text_cfg, sizeof(g_text_cfg));
    int fd = fs_open(g_text_cfg, FS_O_RDONLY);
    if (fd < 0) return;
    char buf[128];
    int n = fs_read(fd, buf, sizeof(buf) - 1);
    fs_close(fd);
    if (n <= 0) return;
    buf[n] = 0;
    const char *p = buf;
    while (*p) {
        if (strncmp(p, "lcd=", 4) == 0) g_text_lcd = (p[4] == '0') ? 0 : 1;
        else if (strncmp(p, "dpi=", 4) == 0) {
            int v = 0;
            const char *q = p + 4;
            while (*q >= '0' && *q <= '9') v = v * 10 + (*q++ - '0');
            if (v >= 48 && v <= 384) g_text_dpi = v;
        }
        while (*p && *p != '\n') p++;
        if (*p) p++;
    }
}

static void swatch_rect(int i, int *x, int *y) {
    int card_x = NAV_W + 24;
    *x = card_x + 28 + i * 52;
    *y = 200 + 74;            /* 强调色卡片内的色块中心 */
}

static void wall_chip_rect(int i, int *x, int *y, int *w, int *h) {
    *x = NAV_W + 24 + 28 + i * 140;
    *y = 444 + 62;
    *w = 132;
    *h = 26;
}

/* 文字模式 / DPI 小胶囊按钮 */
static void text_chip_rect(int row, int i, int *x, int *y, int *w, int *h) {
    *x = NAV_W + 40 + i * 104;
    *y = 386 + row * 24;
    *w = 96;
    *h = 20;
}

static void wall_cfg_path(char *out, int sz) {
    const char *home = getenv("USERPROFILE");
    char fb[128];
    if (!home || !home[0]) {
        snprintf(fb, sizeof(fb), "SYS:\\USERS\\%s", "test");
        home = fb;
    }
    snprintf(out, sz, "%s\\WALLPAPER.CFG", home);
}

static int name_is_bmp(const char *name) {
    int n = (int)strlen(name);
    if (n < 5 || name[n - 4] != '.') return 0;
    char c = name[n - 3];
    if (c >= 'a' && c <= 'z') c -= 32;
    if (c != 'B') return 0;
    c = name[n - 2];
    if (c >= 'a' && c <= 'z') c -= 32;
    if (c != 'M') return 0;
    c = name[n - 1];
    if (c >= 'a' && c <= 'z') c -= 32;
    return c == 'P';
}

static void wall_add(const char *path, const char *label) {
    if (g_wall_n >= WALL_MAX) return;
    strncpy(g_wall_paths[g_wall_n], path, sizeof(g_wall_paths[0]) - 1);
    g_wall_paths[g_wall_n][sizeof(g_wall_paths[0]) - 1] = '\0';
    strncpy(g_wall_labels[g_wall_n], label, sizeof(g_wall_labels[0]) - 1);
    g_wall_labels[g_wall_n][sizeof(g_wall_labels[0]) - 1] = '\0';
    g_wall_n++;
}

static void wall_scan_dir(const char *dir) {
    int d = fs_opendir(dir);
    if (d < 0) return;
    struct dirent ent;
    while (fs_readdir(d, &ent) == 1) {
        if (g_wall_n >= WALL_MAX) break;
        if (!ent.name[0]) continue;
        if (ent.attributes & 0x10) continue;
        if (!name_is_bmp(ent.name)) continue;
        char full[256];
        snprintf(full, sizeof(full), "%s\\%s", dir, ent.name);
        wall_add(full, ent.name);
    }
    fs_closedir(d);
}

static void wall_options_init(void) {
    g_wall_n = 0;
    wall_add("DEFAULT", "默认渐变");
    wall_scan_dir("SYS:\\SHARE");

    const char *home = getenv("USERPROFILE");
    char pics[256];
    if (home && home[0]) {
        snprintf(pics, sizeof(pics), "%s\\PICTURES", home);
        wall_scan_dir(pics);
    }

    wall_cfg_path(g_wall_cfg, sizeof(g_wall_cfg));
    g_wall_sel = 0;

    int fd = fs_open(g_wall_cfg, FS_O_RDONLY);
    if (fd < 0) return;
    char buf[256];
    int n = fs_read(fd, buf, sizeof(buf) - 1);
    fs_close(fd);
    if (n <= 0) return;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' ||
                     buf[n - 1] == ' ' || buf[n - 1] == '\t'))
        buf[--n] = '\0';
    for (char *p = buf; *p; p++)
        if (*p == '/') *p = '\\';

    for (int i = 0; i < g_wall_n; i++) {
        if (strcmp(g_wall_paths[i], buf) == 0) { g_wall_sel = i; break; }
    }
}

static void wall_apply(int idx) {
    if (idx < 0 || idx >= g_wall_n) return;
    if (!g_wall_cfg[0]) wall_cfg_path(g_wall_cfg, sizeof(g_wall_cfg));

    int fd = fs_open(g_wall_cfg, FS_O_WRONLY | FS_O_CREAT | FS_O_TRUNC);
    if (fd < 0) {
        set_info("壁纸更新失败", "无法写入 WALLPAPER.CFG。");
        return;
    }
    const char *p = g_wall_paths[idx];
    fs_write(fd, p, (unsigned int)strlen(p));
    fs_close(fd);

    g_wall_sel = idx;
    char msg[96];
    snprintf(msg, sizeof(msg), "已将桌面壁纸设为：%s", g_wall_labels[idx]);
    set_info("壁纸已更新", msg);
}

/* 按像素宽度截断标签，超宽时以 .. 结尾。 */
static void wall_chip_label(int i, char *out, int out_sz, int max_w) {
    const char *src = g_wall_labels[i];
    int n = 0;
    int used = 0;
    while (*src && n < out_sz - 3) {
        uint32_t cp;
        int clen = ufont_utf8_decode((const unsigned char *)src, &cp);
        int cw = mui_font_width((int)cp);
        if (cw <= 0) cw = MUI_FONT_W;
        if (used + cw > max_w) break;
        for (int k = 0; k < clen && n < out_sz - 3; k++) out[n++] = src[k];
        used += cw;
        src += clen;
    }
    out[n] = '\0';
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
                       "主题、强调色、壁纸与桌面效果。",
                       MUI3_COL_TEXT3, MUI3_COL_BG);

    int card_w = cw - 48;

    /* 主题卡片 */
    mui_card(s, cx + 24, 92, card_w, 96, MUI3_COL_CARD);
    mui_draw_icon(s, cx + 40, 104, 20, MUI3_COL_ACCENT, MUI_ICON_STAR);
    mui_text(s, cx + 72, 104, "主题", MUI3_COL_TEXT, MUI3_COL_CARD);
    mui_draw_text_clip(s, cx + 40, 132, card_w - 32,
                       "选择应用与窗口的明暗模式。", MUI3_COL_TEXT3,
                       MUI3_COL_CARD);

    /* 强调色卡片 */
    int acc_y = 200;
    mui_card(s, cx + 24, acc_y, card_w, 120, MUI3_COL_CARD);
    mui_draw_icon(s, cx + 40, acc_y + 12, 20, MUI3_COL_ACCENT,
                  MUI_ICON_HEART);
    mui_text(s, cx + 72, acc_y + 12, "强调色", MUI3_COL_TEXT,
             MUI3_COL_CARD);
    mui_draw_text_clip(s, cx + 40, acc_y + 40, card_w - 240,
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
    int eff_y = 332;
    mui_card(s, cx + 24, eff_y, card_w, 100, MUI3_COL_CARD);
    mui_draw_icon(s, cx + 40, eff_y + 10, 20, MUI3_COL_ACCENT,
                  MUI_ICON_SETTINGS);
    mui_text(s, cx + 72, eff_y + 10, "效果", MUI3_COL_TEXT,
             MUI3_COL_CARD);

    /* 文字渲染：灰度 / ClearType + DPI（写入 TEXT.CFG，重开应用生效） */
    for (int row = 0; row < 2; row++) {
        for (int i = 0; i < 2; i++) {
            int bx, by, bw, bh;
            text_chip_rect(row, i, &bx, &by, &bw, &bh);
            int on = (row == 0) ? ((i == 0) ? !g_text_lcd : g_text_lcd)
                                : ((i == 0) ? (g_text_dpi == 96)
                                            : (g_text_dpi != 96));
            unsigned int bg = on ? MUI3_COL_ACCENT : 0x3A3A3A;
            unsigned int fg = on ? 0x002B36 : MUI3_COL_TEXT;
            mui_draw_rrect(s, bx, by, bw, bh, MUI3_RADIUS_SM, bg);
            const char *label = (row == 0) ? (i == 0 ? "灰度" : "ClearType")
                                           : (i == 0 ? "96 DPI" : "120 DPI");
            mui_text(s, bx + (bw - mui_text_width(label)) / 2,
                     by + (bh - MUI_FONT_H) / 2, label, fg, bg);
        }
    }

    /* 壁纸卡片 */
    int wy = 444;
    mui_card(s, cx + 24, wy, card_w, 100, MUI3_COL_CARD);
    mui_draw_icon(s, cx + 40, wy + 10, 20, MUI3_COL_ACCENT, MUI_ICON_HOME);
    mui_text(s, cx + 72, wy + 10, "壁纸", MUI3_COL_TEXT, MUI3_COL_CARD);
    mui_draw_text_clip(s, cx + 40, wy + 36, card_w - 32,
                       "选择桌面背景，保存后立即生效。", MUI3_COL_TEXT3,
                       MUI3_COL_CARD);

    for (int i = 0; i < g_wall_n; i++) {
        int bx, by, bw, bh;
        wall_chip_rect(i, &bx, &by, &bw, &bh);
        unsigned int bg = (i == g_wall_sel) ? MUI3_COL_ACCENT : 0x3A3A3A;
        unsigned int fg = (i == g_wall_sel) ? 0x002B36 : MUI3_COL_TEXT;
        mui_draw_rrect(s, bx, by, bw, bh, MUI3_RADIUS_SM, bg);

        char label[32];
        wall_chip_label(i, label, sizeof(label), bw - 16);
        mui_text(s, bx + (bw - mui_text_width(label)) / 2,
                 by + (bh - MUI_FONT_H) / 2, label, fg, bg);
    }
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

    for (int i = 0; i < g_wall_n; i++) {
        int bx, by, bw, bh;
        wall_chip_rect(i, &bx, &by, &bw, &bh);
        if (x >= bx && x < bx + bw && y >= by && y < by + bh) {
            wall_apply(i);
            return;
        }
    }

    for (int row = 0; row < 2; row++) {
        for (int i = 0; i < 2; i++) {
            int bx, by, bw, bh;
            text_chip_rect(row, i, &bx, &by, &bw, &bh);
            if (x < bx || x >= bx + bw || y < by || y >= by + bh) continue;
            if (row == 0) {
                g_text_lcd = (i == 1);
                text_set_lcd(g_text_lcd);
                set_info("文字渲染已更新",
                         g_text_lcd ? "已启用 ClearType 子像素渲染。"
                                    : "已切换为灰度抗锯齿。");
            } else {
                g_text_dpi = (i == 0) ? 96 : 120;
                text_set_dpi(g_text_dpi);
                set_info("DPI 已更新",
                         g_text_dpi == 96 ? "已使用 96 DPI。"
                                          : "已使用 120 DPI。");
            }
            text_cfg_write();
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

    wall_options_init();
    text_cfg_init();

    mui_widget_init(&g_root, 0, 0, WIN_W, WIN_H);
    g_root.on_paint = root_paint;
    g_root.on_mouse_up = root_mouse_up;
    g_ctx.root = &g_root;

    mui_navigationview_init(&g_nav, 0, 0, NAV_W, WIN_H, "设置");
    mui_navigationview_add(&g_nav, MUI_ICON_STAR, "个性化");
    mui_widget_add_child(&g_root, &g_nav.base);

    mui_radio_init(&g_radio_dark, NAV_W + 40, 150, 140, "深色");
    g_radio_dark.checked = 1;
    g_radio_dark.on_change = on_theme_dark;
    mui_widget_add_child(&g_root, &g_radio_dark.base);

    mui_radio_init(&g_radio_light, NAV_W + 196, 150, 160, "浅色");
    g_radio_light.base.disabled = 1;
    mui_widget_add_child(&g_root, &g_radio_light.base);

    mui_toggle_init(&g_toggle_transparency, NAV_W + 72, 362, 200,
                    "透明效果");
    g_toggle_transparency.on = 1;
    g_toggle_transparency.on_change = on_transparency;
    mui_widget_add_child(&g_root, &g_toggle_transparency.base);

    mui_toggle_init(&g_toggle_anim, NAV_W + 300, 362, 200, "动画效果");
    g_toggle_anim.on = 1;
    g_toggle_anim.on_change = on_anim;
    mui_widget_add_child(&g_root, &g_toggle_anim.base);

    mui_infobar_init(&g_info, NAV_W + 24, WIN_H - 64, WIN_W - NAV_W - 48, 48);
    mui_infobar_set(&g_info, MUI_INFO_INFO, "个性化设置就绪",
                    "点击强调色或壁纸可立即预览。");
    mui_widget_add_child(&g_root, &g_info.base);

    mui_context_run(&g_ctx);
    mui_context_destroy(&g_ctx);
    return 0;
}
