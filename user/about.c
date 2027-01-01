/* 关于 —— WinUI 3 风格系统信息页。 */
#include "methylui/mui.h"
#include "syscall.h"
#include "stdio.h"
#include "string.h"
#include "auth_proto.h"
#include <stdint.h>

#define W 620
#define H 448

static struct mui_context g_ctx;
static struct mui_widget  g_root;
static struct mui_button  g_btn_settings, g_btn_gallery, g_btn_close;
static struct mui_infobar g_info;

static int spawn_app(const char *path, int forward_accounts) {
    char *argv[] = { (char *)path, NULL };
    struct spawn_params sp;
    memset(&sp, 0, sizeof(sp));
    sp.size = sizeof(sp);
    sp.in_fd = SPAWN_FD_INHERIT;
    sp.out_fd = SPAWN_FD_INHERIT;
    sp.err_fd = SPAWN_FD_INHERIT;
    sp.in_pipe = -1; sp.out_pipe = -1; sp.err_pipe = -1;
    sp.in_pty = -1;  sp.out_pty = -1;  sp.err_pty = -1;
    sp.child_class = CLASS_USER;
    sp.child_caps = 0;
    if (forward_accounts &&
        pipe_avail(AUTH_ADMIN_SESSION_REQ_HANDLE) >= 0 &&
        pipe_avail(AUTH_ADMIN_SESSION_REP_HANDLE) >= 0) {
        /* 把账户管理通道转交给 SETTINGS（关于页自身也持有该槽位）。 */
        sp.inherit_count = 2;
        sp.inherit_from[0] = AUTH_ADMIN_SESSION_REQ_HANDLE;
        sp.inherit_to[0] = AUTH_ADMIN_SESSION_REQ_HANDLE;
        sp.inherit_from[1] = AUTH_ADMIN_SESSION_REP_HANDLE;
        sp.inherit_to[1] = AUTH_ADMIN_SESSION_REP_HANDLE;
    }
    int h = proc_spawn(path, argv, &sp);
    if (h >= 0) proc_close(h);
    return h;
}

static void on_settings(struct mui_button *b) {
    (void)b;
    int r = spawn_app("SYS:/SYSTEM/BIN/SETTINGS", 1);
    mui_infobar_set(&g_info,
                    r >= 0 ? MUI_INFO_SUCCESS : MUI_INFO_ERROR,
                    r >= 0 ? "已打开设置" : "无法打开设置",
                    r >= 0 ? "可以在“用户控制”中管理账户，或在“个性化”中调整主题。"
                           : "请确认 SYS:/SYSTEM/BIN/SETTINGS 存在。");
    g_root.dirty = 1;
}

static void on_gallery(struct mui_button *b) {
    (void)b;
    int r = spawn_app("SYS:/SYSTEM/BIN/GALLERY", 0);
    mui_infobar_set(&g_info,
                    r >= 0 ? MUI_INFO_SUCCESS : MUI_INFO_ERROR,
                    r >= 0 ? "已打开控件库" : "无法打开控件库",
                    r >= 0 ? "MethylUI 3 的 WinUI 3 控件全部在此展示。"
                           : "请确认 SYS:/SYSTEM/BIN/GALLERY 存在。");
    g_root.dirty = 1;
}

static void on_close(struct mui_button *b) {
    (void)b;
    g_ctx.close_requested = 1;
}

static void root_paint(struct mui_widget *w, struct mui_surface *s,
                       int ax, int ay) {
    (void)w; (void)ay;
    mui_fill(s, ax, 0, w->w, w->h, MUI3_COL_BG);

    mui_draw_circle(s, ax + 62, 68, 30, 0x2F3B45);
    mui_draw_icon(s, ax + 44, 50, 36, MUI3_COL_ACCENT, MUI_ICON_GLOBE);
    mui_draw_text_2x(s, ax + 108, 44, "HeliumOS", MUI3_COL_TEXT,
                     MUI3_COL_BG);
    mui_draw_text_clip(s, ax + 110, 80, w->w - 140,
                       "WinUI 3 Edition · 261205", MUI3_COL_TEXT3,
                       MUI3_COL_BG);

    mui_card(s, ax + 24, 120, w->w - 48, 150, MUI3_COL_CARD);
    mui_draw_icon(s, ax + 44, 142, 20, MUI3_COL_ACCENT, MUI_ICON_INFO);
    mui_text(s, ax + 74, 140, "系统信息", MUI3_COL_TEXT, MUI3_COL_CARD);
    const char *lines[4] = {
        "内核：32-bit x86 · 多线程线程组 · FAT32/VFS · WM 图形服务",
        "界面：MethylUI 3 —— WinUI 3 控件全部本地实现",
        "网络：rtl8139 / e1000 以太网",
        "开发者：xiaobaoi1 · WBX110822",
    };
    for (int i = 0; i < 4; i++)
        mui_draw_text_clip(s, ax + 44, 170 + i * 24, w->w - 88,
                           lines[i], i == 3 ? MUI3_COL_ACCENT
                                            : MUI3_COL_TEXT2,
                           MUI3_COL_CARD);

    mui_draw_text_clip(s, ax + 24, 292, w->w - 48,
                       "提示：设置与控件库均以当前用户身份运行。",
                       MUI3_COL_TEXT3, MUI3_COL_BG);
}

int main(void) {
    char shm[24], evname[24];
    snprintf(shm, sizeof(shm), "about-%d", proc_getpid());
    snprintf(evname, sizeof(evname), "about-ev-%d", proc_getpid());
    if (mui_context_init(&g_ctx, "关于 HeliumOS", shm, evname,
                         W, H, W, H, W, H) < 0) {
        const char *msg = "about: init failed\n";
        sys_write(2, msg, strlen(msg));
        return 1;
    }

    mui_widget_init(&g_root, 0, 0, W, H);
    g_root.on_paint = root_paint;
    g_ctx.root = &g_root;

    mui_infobar_init(&g_info, 24, 316, W - 48, 56);
    mui_infobar_set(&g_info, MUI_INFO_INFO, "系统运行正常",
                    "MethylUI 3 已接管本窗口控件渲染。");
    mui_widget_add_child(&g_root, &g_info.base);

    mui_button_init(&g_btn_settings, 24, 384, 140, 32, "打开设置",
                    MUI_BTN_ACCENT);
    g_btn_settings.icon = MUI_ICON_SETTINGS;
    g_btn_settings.on_click = on_settings;
    mui_widget_add_child(&g_root, &g_btn_settings.base);

    mui_button_init(&g_btn_gallery, 176, 384, 150, 32, "WinUI 控件库",
                    MUI_BTN_STANDARD);
    g_btn_gallery.icon = MUI_ICON_STAR;
    g_btn_gallery.on_click = on_gallery;
    mui_widget_add_child(&g_root, &g_btn_gallery.base);

    mui_button_init(&g_btn_close, W - 108, 384, 84, 32, "关闭",
                    MUI_BTN_SUBTLE);
    g_btn_close.on_click = on_close;
    mui_widget_add_child(&g_root, &g_btn_close.base);

    mui_context_run(&g_ctx);
    mui_context_destroy(&g_ctx);
    return 0;
}
