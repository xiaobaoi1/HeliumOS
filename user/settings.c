/* 设置 —— WinUI 3 风格，仅保留“个性化”页面。 */
#include "methylui/mui.h"
#include "unicode_font.h"
#include "libtext/text.h"
#include "syscall.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "auth_proto.h"
#include <stdint.h>

#define WIN_W 900
#define WIN_H 620
#define NAV_W 240

#define WALL_MAX 4

#define PAGE_PERSONALIZE 0
#define PAGE_ACCOUNTS    1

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
static int g_page = PAGE_PERSONALIZE;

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

/* ============================================================
 * 用户控制：账户与分组管理（通过匿名管理通道访问 AUTH 服务）
 * ============================================================ */

struct mui_contentdialog g_acct_dlg;
static struct auth_reply g_acct_reply;
static int g_acct_loaded;
static int g_acct_tab;          /* 0 = 用户，1 = 分组 */
static int g_acct_sel;
static int g_grp_sel;
static char g_acct_msg[192];
static int g_acct_msg_err;
static uint16_t g_my_uid;

enum {
    FLOW_NONE = 0,
    FLOW_NEW_NAME,
    FLOW_NEW_PASS,
    FLOW_NEW_CONFIRM,
    FLOW_CHPASS_OLD,
    FLOW_CHPASS_NEW,
    FLOW_CHPASS_CONFIRM,
    FLOW_RESET_PASS,
    FLOW_DELETE_CONFIRM,
    FLOW_GROUP_CREATE,
    FLOW_GROUP_DELETE,
    FLOW_GROUP_ADD,
    FLOW_GROUP_REMOVE,
};

static int g_flow = FLOW_NONE;
static char g_flow_user[AUTH_NAME_MAX + 1];
static char g_flow_pass[AUTH_PASS_MAX + 1];
static char g_flow_new[AUTH_PASS_MAX + 1];
static char g_flow_group[AUTH_NAME_MAX + 1];

static void sec_wipe(void *ptr, unsigned int n) {
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (n--) *p++ = 0;
}

static const char *auth_status_text(uint32_t st) {
    switch (st) {
        case AUTH_ST_OK:        return "操作成功";
        case AUTH_ST_FAIL:      return "用户名或密码错误";
        case AUTH_ST_EMPTY:     return "账户库为空";
        case AUTH_ST_LOCKED:    return "账户锁定中";
        case AUTH_ST_EXISTS:    return "用户名或分组已存在";
        case AUTH_ST_ERROR:     return "认证服务内部错误";
        case AUTH_ST_DENIED:    return "权限不足（需要管理员）";
        case AUTH_ST_NOTFOUND:  return "账户或分组不存在";
        case AUTH_ST_INVALID:   return "参数无效（密码至少 8 位）";
        case AUTH_ST_INUSE:     return "拒绝：不能操作自身或最后一个管理员";
        case AUTH_ST_LIMIT:     return "数量已达上限";
        case AUTH_ST_WRONGPASS: return "当前密码错误";
        case AUTH_ST_DISABLED:  return "账户已禁用";
        default:                return "未知错误";
    }
}

static void acct_set_msg(const char *s, int err) {
    snprintf(g_acct_msg, sizeof(g_acct_msg), "%s", s ? s : "");
    g_acct_msg_err = err;
}

static void acct_set_status(uint32_t st, const char *okmsg) {
    if (st == AUTH_ST_OK) {
        acct_set_msg(okmsg ? okmsg : "操作成功", 0);
    } else {
        char b[128];
        snprintf(b, sizeof(b), "%s (%u)", auth_status_text(st), (unsigned)st);
        acct_set_msg(b, 1);
    }
}

static int acct_write_all(const void *data, unsigned int n) {
    const unsigned char *p = (const unsigned char *)data;
    while (n) {
        int w = pipe_write(AUTH_ADMIN_SESSION_REQ_HANDLE, p, n);
        if (w <= 0) return -1;
        p += w;
        n -= (unsigned int)w;
    }
    return 0;
}

static int acct_read_all(void *data, unsigned int n) {
    unsigned char *p = (unsigned char *)data;
    while (n) {
        int r = pipe_read(AUTH_ADMIN_SESSION_REP_HANDLE, p, n);
        if (r <= 0) return -1;
        p += r;
        n -= (unsigned int)r;
    }
    return 0;
}

static int acct_rpc(uint32_t type, const char *username, const char *password,
                    const char *new_password, const char *group,
                    struct auth_reply *rep) {
    struct auth_request req;
    memset(&req, 0, sizeof(req));
    req.magic = AUTH_REQ_MAGIC;
    req.type = type;
    req.pid = (uint32_t)proc_getpid();
    if (username) {
        unsigned int n = (unsigned int)strlen(username);
        if (n > AUTH_NAME_MAX) n = AUTH_NAME_MAX;
        memcpy(req.username, username, n);
    }
    if (password) {
        unsigned int n = (unsigned int)strlen(password);
        if (n > AUTH_PASS_MAX) n = AUTH_PASS_MAX;
        memcpy(req.password, password, n);
    }
    if (new_password) {
        unsigned int n = (unsigned int)strlen(new_password);
        if (n > AUTH_PASS_MAX) n = AUTH_PASS_MAX;
        memcpy(req.new_password, new_password, n);
    }
    if (group) {
        unsigned int n = (unsigned int)strlen(group);
        if (n > AUTH_NAME_MAX) n = AUTH_NAME_MAX;
        memcpy(req.group, group, n);
    }
    memset(rep, 0, sizeof(*rep));
    int rc = acct_write_all(&req, sizeof(req));
    sec_wipe(&req, sizeof(req));
    if (rc < 0) return -1;
    if (acct_read_all(rep, sizeof(*rep)) < 0) return -1;
    if (rep->magic != AUTH_REP_MAGIC) return -1;
    return 0;
}

static int acct_is_admin(void) {
    return g_acct_loaded && g_acct_reply.is_admin;
}

static int acct_info_is_admin(const struct auth_account_info *a) {
    if (!a) return 0;
    if (a->gid == AUTH_GID_ADMIN) return 1;
    for (uint32_t i = 0; i < a->ngroups && i < AUTH_GROUPS_MAX; i++)
        if (a->groups[i] == AUTH_GID_ADMIN) return 1;
    return 0;
}

static struct auth_account_info *sel_account(void) {
    if (!g_acct_loaded || g_acct_sel < 0 ||
        g_acct_sel >= (int)g_acct_reply.count)
        return NULL;
    return &g_acct_reply.accounts[g_acct_sel];
}

static struct auth_group_info *sel_group(void) {
    if (!g_acct_loaded || g_grp_sel < 0 ||
        g_grp_sel >= (int)g_acct_reply.group_count)
        return NULL;
    return &g_acct_reply.groups[g_grp_sel];
}

static const char *group_name_for_gid(uint16_t gid) {
    for (uint32_t i = 0; i < g_acct_reply.group_count; i++) {
        if (g_acct_reply.groups[i].gid == gid)
            return g_acct_reply.groups[i].name;
    }
    return NULL;
}

static void acct_find_self(char *name, unsigned int cap) {
    name[0] = 0;
    if (g_acct_loaded) {
        for (uint32_t i = 0; i < g_acct_reply.count; i++) {
            if (g_acct_reply.accounts[i].uid == g_my_uid) {
                snprintf(name, cap, "%s", g_acct_reply.accounts[i].username);
                return;
            }
        }
    }
    const char *env = getenv("USER");
    if (env && env[0]) snprintf(name, cap, "%s", env);
}

static void acct_refresh(void) {
    static struct auth_reply rep;
    if (acct_rpc(AUTH_OP_LIST, NULL, NULL, NULL, NULL, &rep) < 0) {
        g_acct_loaded = 0;
        memset(&g_acct_reply, 0, sizeof(g_acct_reply));
        acct_set_msg("无法连接账户服务：请从桌面开始菜单打开设置。", 1);
        g_root.dirty = 1;
        return;
    }
    g_acct_reply = rep;
    g_acct_loaded = 1;
    if (g_acct_reply.count == 0) {
        g_acct_sel = 0;
    } else if (g_acct_sel >= (int)g_acct_reply.count || g_acct_sel < 0) {
        g_acct_sel = 0;
    }
    if (g_acct_reply.group_count == 0) {
        g_grp_sel = 0;
    } else if (g_grp_sel >= (int)g_acct_reply.group_count || g_grp_sel < 0) {
        g_grp_sel = 0;
    }
    g_root.dirty = 1;
}

static void acct_do_refresh_msg(void) {
    acct_refresh();
    if (g_acct_loaded) acct_set_msg("列表已刷新。", 0);
}

static void dlg_open(const char *title, const char *message,
                     const char *primary, int password) {
    mui_contentdialog_open(&g_acct_dlg, title, message, primary, "取消",
                           password);
}

static void start_new_user(void) {
    if (!acct_is_admin()) {
        acct_set_msg("需要管理员权限才能创建用户。", 1);
        return;
    }
    g_flow = FLOW_NEW_NAME;
    g_flow_user[0] = 0;
    g_flow_pass[0] = 0;
    g_flow_new[0] = 0;
    dlg_open("新建用户", "请输入新用户名（字母/数字/._-，最多 31 位）。",
             "下一步", 0);
}

static void start_chpass(void) {
    g_flow = FLOW_CHPASS_OLD;
    g_flow_pass[0] = 0;
    g_flow_new[0] = 0;
    dlg_open("修改密码", "请输入当前密码以验证身份。", "下一步", 1);
}

static void start_reset(void) {
    struct auth_account_info *a = sel_account();
    if (!a) { acct_set_msg("请先在左侧选择一个账户。", 1); return; }
    if (!acct_is_admin()) {
        acct_set_msg("需要管理员权限才能重置密码。", 1);
        return;
    }
    snprintf(g_flow_user, sizeof(g_flow_user), "%s", a->username);
    g_flow = FLOW_RESET_PASS;
    char msg[160];
    snprintf(msg, sizeof(msg), "为账户 %s 设置新密码（至少 8 位）。",
             g_flow_user);
    dlg_open("重置密码", msg, "重置", 1);
}

static void start_toggle_disable(void) {
    struct auth_account_info *a = sel_account();
    if (!a) { acct_set_msg("请先在左侧选择一个账户。", 1); return; }
    if (!acct_is_admin()) {
        acct_set_msg("需要管理员权限才能禁用或启用账户。", 1);
        return;
    }
    int disable = !(a->flags & AUTH_ACCOUNT_DISABLED);
    static struct auth_reply rep;
    if (acct_rpc(disable ? AUTH_OP_DISABLE : AUTH_OP_ENABLE, a->username,
                 NULL, NULL, NULL, &rep) < 0) {
        acct_set_msg("无法连接账户服务。", 1);
        return;
    }
    acct_set_status(rep.status, disable ? "账户已禁用" : "账户已启用");
    acct_refresh();
}

static void start_unlock(void) {
    struct auth_account_info *a = sel_account();
    if (!a) { acct_set_msg("请先在左侧选择一个账户。", 1); return; }
    if (!acct_is_admin()) {
        acct_set_msg("需要管理员权限才能解锁账户。", 1);
        return;
    }
    static struct auth_reply rep;
    if (acct_rpc(AUTH_OP_UNLOCK, a->username, NULL, NULL, NULL, &rep) < 0) {
        acct_set_msg("无法连接账户服务。", 1);
        return;
    }
    acct_set_status(rep.status, "账户锁定已解除");
    acct_refresh();
}

static void start_delete(void) {
    struct auth_account_info *a = sel_account();
    if (!a) { acct_set_msg("请先在左侧选择一个账户。", 1); return; }
    if (!acct_is_admin()) {
        acct_set_msg("需要管理员权限才能删除账户。", 1);
        return;
    }
    snprintf(g_flow_user, sizeof(g_flow_user), "%s", a->username);
    g_flow = FLOW_DELETE_CONFIRM;
    char msg[160];
    snprintf(msg, sizeof(msg),
             "将删除账户 %s。请输入 DELETE 确认（用户目录保留）。",
             g_flow_user);
    dlg_open("删除账户", msg, "删除", 0);
}

static void start_group_create(void) {
    if (!acct_is_admin()) {
        acct_set_msg("需要管理员权限才能新建分组。", 1);
        return;
    }
    g_flow = FLOW_GROUP_CREATE;
    dlg_open("新建分组", "请输入分组名（字母/数字/._-，最多 31 位）。",
             "创建", 0);
}

static void start_group_delete(void) {
    struct auth_group_info *g = sel_group();
    if (!g) { acct_set_msg("请先在左侧选择一个分组。", 1); return; }
    if (!acct_is_admin()) {
        acct_set_msg("需要管理员权限才能删除分组。", 1);
        return;
    }
    if (strcmp(g->name, AUTH_GROUP_ADMIN_NAME) == 0) {
        acct_set_msg("内置 admin 分组不能删除。", 1);
        return;
    }
    snprintf(g_flow_group, sizeof(g_flow_group), "%s", g->name);
    g_flow = FLOW_GROUP_DELETE;
    char msg[160];
    snprintf(msg, sizeof(msg),
             "将删除分组 %s 并清除其成员关系。请输入 DELETE 确认。",
             g_flow_group);
    dlg_open("删除分组", msg, "删除", 0);
}

static void start_group_add(void) {
    struct auth_group_info *g = sel_group();
    if (!g) { acct_set_msg("请先在左侧选择一个分组。", 1); return; }
    if (!acct_is_admin()) {
        acct_set_msg("需要管理员权限才能添加分组成员。", 1);
        return;
    }
    snprintf(g_flow_group, sizeof(g_flow_group), "%s", g->name);
    g_flow = FLOW_GROUP_ADD;
    char msg[160];
    snprintf(msg, sizeof(msg), "输入要加入分组 %s 的用户名。", g_flow_group);
    dlg_open("添加成员", msg, "添加", 0);
}

static void start_group_remove(void) {
    struct auth_group_info *g = sel_group();
    if (!g) { acct_set_msg("请先在左侧选择一个分组。", 1); return; }
    if (!acct_is_admin()) {
        acct_set_msg("需要管理员权限才能移除分组成员。", 1);
        return;
    }
    snprintf(g_flow_group, sizeof(g_flow_group), "%s", g->name);
    g_flow = FLOW_GROUP_REMOVE;
    char msg[160];
    snprintf(msg, sizeof(msg), "输入要从分组 %s 移除的用户名。", g_flow_group);
    dlg_open("移除成员", msg, "移除", 0);
}

static void acct_dialog_finished(void) {
    char input[129];
    int result = g_acct_dlg.result;
    const char *txt = mui_contentdialog_text(&g_acct_dlg);
    snprintf(input, sizeof(input), "%s", txt ? txt : "");

    if (result != 1) {
        g_flow = FLOW_NONE;
        sec_wipe(g_flow_pass, sizeof(g_flow_pass));
        sec_wipe(g_flow_new, sizeof(g_flow_new));
        sec_wipe(input, sizeof(input));
        acct_set_msg("操作已取消。", 0);
        g_root.dirty = 1;
        return;
    }

    static struct auth_reply rep;

    switch (g_flow) {
    case FLOW_NEW_NAME:
        if (!input[0]) {
            acct_set_msg("用户名不能为空。", 1);
            dlg_open("新建用户", "用户名不能为空，请重新输入。", "下一步", 0);
            break;
        }
        snprintf(g_flow_user, sizeof(g_flow_user), "%s", input);
        g_flow = FLOW_NEW_PASS;
        dlg_open("新建用户", "请输入密码（至少 8 位）。", "下一步", 1);
        break;

    case FLOW_NEW_PASS:
        if (strlen(input) < 8) {
            acct_set_msg("密码至少需要 8 位。", 1);
            dlg_open("新建用户", "密码至少 8 位，请重新输入。", "下一步", 1);
            break;
        }
        snprintf(g_flow_pass, sizeof(g_flow_pass), "%s", input);
        g_flow = FLOW_NEW_CONFIRM;
        dlg_open("新建用户", "请再次输入密码以确认。", "创建", 1);
        break;

    case FLOW_NEW_CONFIRM:
        if (strcmp(input, g_flow_pass) != 0) {
            acct_set_msg("两次输入的密码不一致。", 1);
            g_flow = FLOW_NEW_PASS;
            sec_wipe(g_flow_pass, sizeof(g_flow_pass));
            dlg_open("新建用户", "两次密码不一致，请重新输入密码。",
                     "下一步", 1);
            break;
        }
        if (acct_rpc(AUTH_OP_CREATE, g_flow_user, g_flow_pass,
                     NULL, NULL, &rep) < 0) {
            acct_set_msg("无法连接账户服务。", 1);
        } else {
            acct_set_status(rep.status, "用户已创建");
        }
        sec_wipe(g_flow_pass, sizeof(g_flow_pass));
        g_flow = FLOW_NONE;
        acct_refresh();
        break;

    case FLOW_CHPASS_OLD:
        if (!input[0]) {
            acct_set_msg("当前密码不能为空。", 1);
            dlg_open("修改密码", "请输入当前密码以验证身份。", "下一步", 1);
            break;
        }
        snprintf(g_flow_pass, sizeof(g_flow_pass), "%s", input);
        g_flow = FLOW_CHPASS_NEW;
        dlg_open("修改密码", "请输入新密码（至少 8 位）。", "下一步", 1);
        break;

    case FLOW_CHPASS_NEW:
        if (strlen(input) < 8) {
            acct_set_msg("密码至少需要 8 位。", 1);
            dlg_open("修改密码", "新密码至少 8 位，请重新输入。", "下一步", 1);
            break;
        }
        snprintf(g_flow_new, sizeof(g_flow_new), "%s", input);
        g_flow = FLOW_CHPASS_CONFIRM;
        dlg_open("修改密码", "请再次输入新密码以确认。", "保存", 1);
        break;

    case FLOW_CHPASS_CONFIRM:
        if (strcmp(input, g_flow_new) != 0) {
            acct_set_msg("两次输入的新密码不一致。", 1);
            g_flow = FLOW_CHPASS_NEW;
            sec_wipe(g_flow_new, sizeof(g_flow_new));
            dlg_open("修改密码", "两次输入不一致，请重新输入新密码。",
                     "下一步", 1);
            break;
        }
        if (acct_rpc(AUTH_OP_CHPASS, NULL, g_flow_pass, g_flow_new,
                     NULL, &rep) < 0) {
            acct_set_msg("无法连接账户服务。", 1);
        } else {
            acct_set_status(rep.status, "密码已修改");
        }
        sec_wipe(g_flow_pass, sizeof(g_flow_pass));
        sec_wipe(g_flow_new, sizeof(g_flow_new));
        g_flow = FLOW_NONE;
        acct_refresh();
        break;

    case FLOW_RESET_PASS:
        if (strlen(input) < 8) {
            acct_set_msg("密码至少需要 8 位。", 1);
            dlg_open("重置密码", "新密码至少 8 位，请重新输入。", "重置", 1);
            break;
        }
        if (acct_rpc(AUTH_OP_RESET, g_flow_user, NULL, input,
                     NULL, &rep) < 0) {
            acct_set_msg("无法连接账户服务。", 1);
        } else {
            acct_set_status(rep.status, "密码已重置");
        }
        g_flow = FLOW_NONE;
        acct_refresh();
        break;

    case FLOW_DELETE_CONFIRM:
        if (strcmp(input, "DELETE") != 0) {
            acct_set_msg("确认文本不匹配，已取消删除。", 1);
            g_flow = FLOW_NONE;
            break;
        }
        if (acct_rpc(AUTH_OP_DELETE, g_flow_user, NULL, NULL,
                     NULL, &rep) < 0) {
            acct_set_msg("无法连接账户服务。", 1);
        } else {
            acct_set_status(rep.status, "账户已删除");
            if (rep.status == AUTH_ST_OK) acct_set_msg("账户已删除。", 0);
        }
        g_flow = FLOW_NONE;
        acct_refresh();
        break;

    case FLOW_GROUP_CREATE:
        if (!input[0]) {
            acct_set_msg("分组名不能为空。", 1);
            dlg_open("新建分组", "分组名不能为空，请重新输入。", "创建", 0);
            break;
        }
        if (acct_rpc(AUTH_OP_GROUP_CREATE, NULL, NULL, NULL,
                     input, &rep) < 0) {
            acct_set_msg("无法连接账户服务。", 1);
        } else {
            acct_set_status(rep.status, "分组已创建");
        }
        g_flow = FLOW_NONE;
        acct_refresh();
        break;

    case FLOW_GROUP_DELETE:
        if (strcmp(input, "DELETE") != 0) {
            acct_set_msg("确认文本不匹配，已取消删除。", 1);
            g_flow = FLOW_NONE;
            break;
        }
        if (acct_rpc(AUTH_OP_GROUP_DELETE, NULL, NULL, NULL,
                     g_flow_group, &rep) < 0) {
            acct_set_msg("无法连接账户服务。", 1);
        } else {
            acct_set_status(rep.status, "分组已删除");
        }
        g_flow = FLOW_NONE;
        acct_refresh();
        break;

    case FLOW_GROUP_ADD:
        if (!input[0]) {
            acct_set_msg("用户名不能为空。", 1);
            break;
        }
        if (acct_rpc(AUTH_OP_GROUP_ADD, input, NULL, NULL,
                     g_flow_group, &rep) < 0) {
            acct_set_msg("无法连接账户服务。", 1);
        } else {
            acct_set_status(rep.status, "成员已加入分组");
        }
        g_flow = FLOW_NONE;
        acct_refresh();
        break;

    case FLOW_GROUP_REMOVE:
        if (!input[0]) {
            acct_set_msg("用户名不能为空。", 1);
            break;
        }
        if (acct_rpc(AUTH_OP_GROUP_REMOVE, input, NULL, NULL,
                     g_flow_group, &rep) < 0) {
            acct_set_msg("无法连接账户服务。", 1);
        } else {
            acct_set_status(rep.status, "成员已移出分组");
        }
        g_flow = FLOW_NONE;
        acct_refresh();
        break;

    default:
        g_flow = FLOW_NONE;
        break;
    }
    sec_wipe(input, sizeof(input));
    g_root.dirty = 1;
}

static int settings_overlay_active(void *p) {
    (void)p;
    return g_acct_dlg.active;
}

static int settings_overlay_paint(void *p, struct mui_surface *s,
                                  int cw, int ch) {
    (void)p;
    if (g_acct_dlg.active) mui_contentdialog_paint(&g_acct_dlg, s, cw, ch);
    return 1;
}

static int settings_overlay_dispatch(void *p, struct wm_event *ev) {
    (void)p;
    if (!g_acct_dlg.active) return 0;
    mui_contentdialog_dispatch(&g_acct_dlg, ev);
    if (!g_acct_dlg.active) acct_dialog_finished();
    return 1;
}

/* ---- 用户控制页面几何 ---- */

#define AC_BTN_W 147
#define AC_BTN_H 30

static void acct_btn_rect(int index, int *x, int *y, int *w, int *h) {
    int col = index % 2;
    int row = index / 2;
    *x = NAV_W + 24 + 302 + 4 + col * (AC_BTN_W + 8);
    *y = 320 + row * 36;
    *w = AC_BTN_W;
    *h = AC_BTN_H;
}

static void acct_tab_rect(int i, int *x, int *y, int *w, int *h) {
    *x = NAV_W + 32 + i * 104;
    *y = 78;
    *w = 96;
    *h = 28;
}

static void draw_acct_btn(struct mui_surface *s, int x, int y, int w, int h,
                          const char *label, int enabled, int accent) {
    unsigned int bg = enabled
        ? (accent ? MUI3_COL_ACCENT : MUI3_COL_CARD)
        : 0x2A2A2A;
    unsigned int fg = enabled
        ? (accent ? MUI3_COL_ACCENT_FG : MUI3_COL_TEXT)
        : MUI3_COL_DISABLED;
    mui_draw_rrect(s, x, y, w, h, MUI3_RADIUS_SM, bg);
    if (!accent)
        mui_draw_rframe(s, x, y, w, h, MUI3_RADIUS_SM, MUI3_COL_STROKE_SOFT,
                        bg);
    mui_text(s, x + (w - mui_text_width(label)) / 2,
             y + (h - MUI_FONT_H) / 2, label, fg, bg);
}

static void paint_user_list(struct mui_surface *s, int ax) {
    int bx = ax + NAV_W + 24, by = 138, bw = 290, bh = 372;
    mui_card(s, bx, by, bw, bh, MUI3_COL_CARD);
    mui_draw_icon(s, bx + 14, by + 12, 16, MUI3_COL_ACCENT, MUI_ICON_PERSON);
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "账户 (%u 个)", (unsigned)g_acct_reply.count);
    mui_text(s, bx + 38, by + 12, hdr, MUI3_COL_TEXT, MUI3_COL_CARD);

    if (!g_acct_loaded) {
        mui_draw_text_clip(s, bx + 16, by + 52, bw - 32,
                           "账户服务不可用。", MUI3_COL_TEXT3, MUI3_COL_CARD);
        return;
    }
    if (g_acct_reply.count == 0) {
        mui_draw_text_clip(s, bx + 16, by + 52, bw - 32,
                           "暂无账户。", MUI3_COL_TEXT3, MUI3_COL_CARD);
        return;
    }
    int ry = by + 40;
    int shown = 0;
    for (uint32_t i = 0; i < g_acct_reply.count && shown < 12; i++, shown++) {
        struct auth_account_info *a = &g_acct_reply.accounts[i];
        int sel = ((int)i == g_acct_sel);
        unsigned int rowbg = sel ? MUI3_COL_SELECTED : MUI3_COL_CARD;
        if (sel) {
            mui_draw_rrect(s, bx + 6, ry, bw - 12, 26, MUI3_RADIUS_SM, rowbg);
            mui_fill(s, bx + 8, ry + 5, 3, 16, MUI3_COL_SELECT_BAR);
        }
        char label[128];
        snprintf(label, sizeof(label), "%s%s%s%s%s",
                 a->username,
                 acct_info_is_admin(a) ? " [管理员]" : "",
                 (a->flags & AUTH_ACCOUNT_DISABLED) ? " [禁用]" : "",
                 a->lock_seconds ? " [锁定]" : "",
                 a->uid == g_my_uid ? " (我)" : "");
        mui_draw_text_clip(s, bx + 18, ry + 5, bw - 32, label,
                           a->flags & AUTH_ACCOUNT_DISABLED
                               ? MUI3_COL_WARN : MUI3_COL_TEXT,
                           rowbg);
        ry += 28;
    }
    if (g_acct_reply.count > 12) {
        char more[48];
        snprintf(more, sizeof(more), "还有 %u 个账户未显示",
                 (unsigned)(g_acct_reply.count - 12));
        mui_text(s, bx + 16, by + bh - 24, more, MUI3_COL_TEXT3,
                 MUI3_COL_CARD);
    }
}

static void paint_user_detail(struct mui_surface *s, int ax) {
    int x = ax + NAV_W + 24 + 302, y = 138, w = 310, h = 170;
    mui_card(s, x, y, w, h, MUI3_COL_CARD);
    struct auth_account_info *a = sel_account();
    if (!a) {
        mui_text(s, x + 16, y + 16, "请在左侧选择账户", MUI3_COL_TEXT3,
                 MUI3_COL_CARD);
        return;
    }
    mui_draw_text_clip(s, x + 16, y + 12, w - 32, a->username,
                       MUI3_COL_TEXT, MUI3_COL_CARD);
    char line[128];
    snprintf(line, sizeof(line), "UID %u   GID %u", (unsigned)a->uid,
             (unsigned)a->gid);
    mui_text(s, x + 16, y + 34, line, MUI3_COL_TEXT3, MUI3_COL_CARD);

    const char *st = (a->flags & AUTH_ACCOUNT_DISABLED) ? "已禁用" : "正常";
    snprintf(line, sizeof(line), "状态：%s    角色：%s", st,
             acct_info_is_admin(a) ? "管理员" : "普通用户");
    mui_text(s, x + 16, y + 54, line,
             (a->flags & AUTH_ACCOUNT_DISABLED) ? MUI3_COL_WARN : MUI3_COL_OK,
             MUI3_COL_CARD);

    if (a->lock_seconds) {
        snprintf(line, sizeof(line), "登录锁定中：剩余 %u 秒",
                 (unsigned)a->lock_seconds);
        mui_text(s, x + 16, y + 74, line, MUI3_COL_WARN, MUI3_COL_CARD);
    } else {
        snprintf(line, sizeof(line), "连续失败次数：%u",
                 (unsigned)a->fail_count);
        mui_text(s, x + 16, y + 74, line, MUI3_COL_TEXT3, MUI3_COL_CARD);
    }

    char groups[160];
    groups[0] = 0;
    unsigned int used = 0;
    for (uint32_t i = 0; i < a->ngroups && i < AUTH_GROUPS_MAX; i++) {
        const char *gn = group_name_for_gid(a->groups[i]);
        char one[40];
        if (gn) snprintf(one, sizeof(one), "%s%s", used ? ", " : "", gn);
        else snprintf(one, sizeof(one), "%sGID %u", used ? ", " : "",
                      (unsigned)a->groups[i]);
        unsigned int len = (unsigned int)strlen(one);
        if (used + len >= sizeof(groups)) break;
        memcpy(groups + used, one, len);
        used += len;
        groups[used] = 0;
    }
    snprintf(line, sizeof(line), "所属分组：%s", used ? groups : "（无）");
    mui_draw_text_clip(s, x + 16, y + 96, w - 32, line, MUI3_COL_TEXT2,
                       MUI3_COL_CARD);
    mui_draw_text_clip(s, x + 16, y + 120, w - 32,
                       a->uid == g_my_uid ? "这是当前登录账户" : "选中账户",
                       MUI3_COL_TEXT3, MUI3_COL_CARD);
}

static void paint_group_list(struct mui_surface *s, int ax) {
    int bx = ax + NAV_W + 24, by = 138, bw = 290, bh = 372;
    mui_card(s, bx, by, bw, bh, MUI3_COL_CARD);
    mui_draw_icon(s, bx + 14, by + 12, 16, MUI3_COL_ACCENT, MUI_ICON_FOLDER);
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "分组 (%u 个)", (unsigned)g_acct_reply.group_count);
    mui_text(s, bx + 38, by + 12, hdr, MUI3_COL_TEXT, MUI3_COL_CARD);

    if (!g_acct_loaded) {
        mui_draw_text_clip(s, bx + 16, by + 52, bw - 32,
                           "账户服务不可用。", MUI3_COL_TEXT3, MUI3_COL_CARD);
        return;
    }
    if (g_acct_reply.group_count == 0) {
        mui_draw_text_clip(s, bx + 16, by + 52, bw - 32,
                           "暂无分组。", MUI3_COL_TEXT3, MUI3_COL_CARD);
        return;
    }
    int ry = by + 40;
    int shown = 0;
    for (uint32_t i = 0; i < g_acct_reply.group_count && shown < 12;
         i++, shown++) {
        struct auth_group_info *g = &g_acct_reply.groups[i];
        int sel = ((int)i == g_grp_sel);
        unsigned int rowbg = sel ? MUI3_COL_SELECTED : MUI3_COL_CARD;
        if (sel) {
            mui_draw_rrect(s, bx + 6, ry, bw - 12, 26, MUI3_RADIUS_SM, rowbg);
            mui_fill(s, bx + 8, ry + 5, 3, 16, MUI3_COL_SELECT_BAR);
        }
        char label[96];
        snprintf(label, sizeof(label), "%s  (GID %u，%u 人)",
                 g->name, (unsigned)g->gid, (unsigned)g->member_count);
        mui_draw_text_clip(s, bx + 18, ry + 5, bw - 32, label,
                           MUI3_COL_TEXT, rowbg);
        ry += 28;
    }
    if (g_acct_reply.group_count > 12) {
        char more[48];
        snprintf(more, sizeof(more), "还有 %u 个分组未显示",
                 (unsigned)(g_acct_reply.group_count - 12));
        mui_text(s, bx + 16, by + bh - 24, more, MUI3_COL_TEXT3,
                 MUI3_COL_CARD);
    }
}

static void paint_group_detail(struct mui_surface *s, int ax) {
    int x = ax + NAV_W + 24 + 302, y = 138, w = 310, h = 170;
    mui_card(s, x, y, w, h, MUI3_COL_CARD);
    struct auth_group_info *g = sel_group();
    if (!g) {
        mui_text(s, x + 16, y + 16, "请在左侧选择分组", MUI3_COL_TEXT3,
                 MUI3_COL_CARD);
        return;
    }
    mui_draw_text_clip(s, x + 16, y + 12, w - 32, g->name,
                       MUI3_COL_TEXT, MUI3_COL_CARD);
    char line[160];
    snprintf(line, sizeof(line), "GID %u    成员 %u 人",
             (unsigned)g->gid, (unsigned)g->member_count);
    mui_text(s, x + 16, y + 36, line, MUI3_COL_TEXT3, MUI3_COL_CARD);

    if (g->gid == AUTH_GID_ADMIN) {
        mui_draw_text_clip(s, x + 16, y + 58, w - 32,
                           "内置管理员分组：成员可管理全部账户与分组。",
                           MUI3_COL_ACCENT, MUI3_COL_CARD);
    }

    if (!acct_is_admin()) {
        mui_draw_text_clip(s, x + 16, y + 86, w - 32,
                           "成员列表仅管理员可见。", MUI3_COL_TEXT3,
                           MUI3_COL_CARD);
        return;
    }
    char members[192];
    members[0] = 0;
    unsigned int used = 0;
    for (uint32_t i = 0; i < g_acct_reply.count; i++) {
        const struct auth_account_info *a = &g_acct_reply.accounts[i];
        int in = (a->gid == g->gid);
        for (uint32_t k = 0; k < a->ngroups && k < AUTH_GROUPS_MAX; k++)
            if (a->groups[k] == g->gid) in = 1;
        if (!in) continue;
        char one[48];
        snprintf(one, sizeof(one), "%s%s", used ? ", " : "", a->username);
        unsigned int len = (unsigned int)strlen(one);
        if (used + len >= sizeof(members)) break;
        memcpy(members + used, one, len);
        used += len;
        members[used] = 0;
    }
    mui_text(s, x + 16, y + 86, "成员：", MUI3_COL_TEXT3, MUI3_COL_CARD);
    mui_draw_text_clip(s, x + 16, y + 106, w - 32,
                       used ? members : "（无）", MUI3_COL_TEXT2,
                       MUI3_COL_CARD);
}

static void account_paint(struct mui_widget *w, struct mui_surface *s, int ax) {
    (void)w;
    int cx = NAV_W, cw = w->w - NAV_W;
    mui_draw_text_2x(s, cx + 32, 20, "用户控制", MUI3_COL_TEXT, MUI3_COL_BG);
    mui_draw_text_clip(s, cx + 32, 54, cw - 64,
                       "管理本机账户：新建、改密、重置、禁用、解锁、删除与分组。",
                       MUI3_COL_TEXT3, MUI3_COL_BG);

    /* 标签页 */
    static const char *const tab_labels[2] = { "用户", "分组" };
    for (int i = 0; i < 2; i++) {
        int tx, ty, tw, th;
        acct_tab_rect(i, &tx, &ty, &tw, &th);
        int sel = (g_acct_tab == i);
        unsigned int bg = sel ? MUI3_COL_ACCENT : MUI3_COL_CARD;
        unsigned int fg = sel ? MUI3_COL_ACCENT_FG : MUI3_COL_TEXT2;
        mui_draw_rrect(s, ax + tx, ty, tw, th, MUI3_RADIUS_SM, bg);
        mui_text(s, ax + tx + (tw - mui_text_width(tab_labels[i])) / 2,
                 ty + (th - MUI_FONT_H) / 2, tab_labels[i], fg, bg);
    }

    /* 消息行 */
    mui_draw_text_clip(s, ax + cx + 32, 112, cw - 64, g_acct_msg,
                       g_acct_msg_err ? MUI3_COL_ERR : MUI3_COL_OK,
                       MUI3_COL_BG);

    int admin = acct_is_admin();
    if (g_acct_tab == 0) {
        paint_user_list(s, ax);
        paint_user_detail(s, ax);

        struct auth_account_info *a = sel_account();
        int has_sel = (a != NULL);
        int is_disabled = has_sel && (a->flags & AUTH_ACCOUNT_DISABLED);
        const char *labels[7] = {
            "新建用户", "刷新",
            "修改密码", "重置密码",
            is_disabled ? "启用账户" : "禁用账户", "解锁",
            "删除账户"
        };
        int enabled[7] = {
            admin, 1,
            1, admin && has_sel,
            admin && has_sel, admin && has_sel,
            admin && has_sel
        };
        for (int i = 0; i < 7; i++) {
            int bx, by, bw, bh;
            acct_btn_rect(i, &bx, &by, &bw, &bh);
            draw_acct_btn(s, ax + bx, by, bw, bh, labels[i], enabled[i],
                          i == 0);
        }
        mui_draw_text_clip(s, ax + cx + 32, 528, cw - 64,
                           "提示：普通用户可查询本人并修改本人密码；其余操作需要管理员（admin 组成员）。",
                           MUI3_COL_TEXT3, MUI3_COL_BG);
    } else {
        paint_group_list(s, ax);
        paint_group_detail(s, ax);
        struct auth_group_info *g = sel_group();
        int has_grp = (g != NULL);
        const char *labels[5] = {
            "新建分组", "删除分组",
            "添加成员", "移除成员",
            "刷新"
        };
        int enabled[5] = {
            admin, admin && has_grp,
            admin && has_grp, admin && has_grp,
            1
        };
        for (int i = 0; i < 5; i++) {
            int bx, by, bw, bh;
            acct_btn_rect(i, &bx, &by, &bw, &bh);
            draw_acct_btn(s, ax + bx, by, bw, bh, labels[i], enabled[i],
                          i == 0);
        }
        mui_draw_text_clip(s, ax + cx + 32, 528, cw - 64,
                           "提示：删除分组会清除成员关系；内置 admin 分组不可删除，且不能移除最后一个管理员。",
                           MUI3_COL_TEXT3, MUI3_COL_BG);
    }
}

static void account_mouse_up(int x, int y) {
    /* 标签页 */
    for (int i = 0; i < 2; i++) {
        int tx, ty, tw, th;
        acct_tab_rect(i, &tx, &ty, &tw, &th);
        if (x >= tx && x < tx + tw && y >= ty && y < ty + th) {
            if (g_acct_tab != i) {
                g_acct_tab = i;
                g_root.dirty = 1;
            }
            return;
        }
    }

    if (g_acct_tab == 0) {
        /* 账户列表 */
        int lx = NAV_W + 24, ly = 138 + 40;
        if (x >= lx && x < lx + 290 && y >= ly && y < ly + 12 * 28) {
            int idx = (y - ly) / 28;
            if (g_acct_loaded && idx >= 0 &&
                idx < (int)g_acct_reply.count) {
                g_acct_sel = idx;
                g_root.dirty = 1;
            }
            return;
        }
        for (int i = 0; i < 7; i++) {
            int bx, by, bw, bh;
            acct_btn_rect(i, &bx, &by, &bw, &bh);
            if (x >= bx && x < bx + bw && y >= by && y < by + bh) {
                switch (i) {
                    case 0: start_new_user(); break;
                    case 1: acct_do_refresh_msg(); break;
                    case 2: start_chpass(); break;
                    case 3: start_reset(); break;
                    case 4: start_toggle_disable(); break;
                    case 5: start_unlock(); break;
                    case 6: start_delete(); break;
                    default: break;
                }
                g_root.dirty = 1;
                return;
            }
        }
    } else {
        /* 分组列表 */
        int lx = NAV_W + 24, ly = 138 + 40;
        if (x >= lx && x < lx + 290 && y >= ly && y < ly + 12 * 28) {
            int idx = (y - ly) / 28;
            if (g_acct_loaded && idx >= 0 &&
                idx < (int)g_acct_reply.group_count) {
                g_grp_sel = idx;
                g_root.dirty = 1;
            }
            return;
        }
        for (int i = 0; i < 5; i++) {
            int bx, by, bw, bh;
            acct_btn_rect(i, &bx, &by, &bw, &bh);
            if (x >= bx && x < bx + bw && y >= by && y < by + bh) {
                switch (i) {
                    case 0: start_group_create(); break;
                    case 1: start_group_delete(); break;
                    case 2: start_group_add(); break;
                    case 3: start_group_remove(); break;
                    case 4: acct_do_refresh_msg(); break;
                    default: break;
                }
                g_root.dirty = 1;
                return;
            }
        }
    }
}

static void settings_set_page(int page) {
    g_page = page;
    int p0 = (page == PAGE_PERSONALIZE);
    g_radio_dark.base.visible = p0;
    g_radio_light.base.visible = p0;
    g_toggle_transparency.base.visible = p0;
    g_toggle_anim.base.visible = p0;
    g_info.base.visible = p0;
    if (!p0) {
        acct_refresh();
        if (g_acct_loaded) {
            char name[40];
            acct_find_self(name, sizeof(name));
            char welcome[128];
            snprintf(welcome, sizeof(welcome), "已连接账户服务，当前用户 %s（%s）。",
                     name[0] ? name : "?", acct_is_admin() ? "管理员" : "普通用户");
            acct_set_msg(welcome, 0);
        }
    }
    g_root.dirty = 1;
}

static void on_nav(struct mui_navigationview *nv, int index) {
    (void)nv;
    settings_set_page(index);
}

/* ---- 原有“个性化”页面 ---- */

static void root_paint(struct mui_widget *w, struct mui_surface *s,
                       int ax, int ay) {
    (void)ay;
    mui_fill(s, ax, 0, w->w, w->h, MUI3_COL_BG);
    if (g_page == PAGE_ACCOUNTS) {
        account_paint(w, s, ax);
        return;
    }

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
    if (g_page == PAGE_ACCOUNTS) {
        account_mouse_up(x, y);
        return;
    }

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

    struct task_cred_info cred;
    memset(&cred, 0, sizeof(cred));
    if (getcred(&cred) == 0) g_my_uid = cred.uid;

    mui_widget_init(&g_root, 0, 0, WIN_W, WIN_H);
    g_root.on_paint = root_paint;
    g_root.on_mouse_up = root_mouse_up;
    g_ctx.root = &g_root;
    g_ctx.overlay = &g_acct_dlg;
    g_ctx.overlay_active = settings_overlay_active;
    g_ctx.overlay_paint = settings_overlay_paint;
    g_ctx.overlay_dispatch = settings_overlay_dispatch;

    mui_navigationview_init(&g_nav, 0, 0, NAV_W, WIN_H, "设置");
    mui_navigationview_add(&g_nav, MUI_ICON_STAR, "个性化");
    mui_navigationview_add(&g_nav, MUI_ICON_PERSON, "用户控制");
    g_nav.on_select = on_nav;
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

    settings_set_page(PAGE_PERSONALIZE);

    mui_context_run(&g_ctx);
    mui_context_destroy(&g_ctx);
    return 0;
}
