#include "syscall.h"
#include "signal.h"
#include "stdio.h"
#include "string.h"
#include "stdlib.h"
#include <stdint.h>
#include "wm_proto.h"
#include "session_proto.h"
#include "auth_proto.h"
#include "wm_font.h"
#include "shm_layout.h"
#include "desktop_gfx.h"
#include "desktop_icons.h"
#include "desktop_wm.h"
#include "desktop_fs.h"
#include "methylui/mui_font.h"

extern char **environ;
#include "methylui/mui_surface.h"
#include "methylui/mui_clip.h"
#include "methylui/mui_list.h"
#include "methylui/mui_textbox.h"
#include "methylui/mui_scroll.h"
#include "methylui/mui_dialog.h"
#include "fm_icons.h"
#include "libdraw/draw.h"
#include "ime.h"

static inline uint64_t tsc_now(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

#define PANEL_H     28
#define MENU_ITEM_H 24
#define MENU_PAD    4
#define MENU_W      160
#define CLOCK_W     80
#define VOL_W       112
#define PREVIEW_W   176
#define PREVIEW_H   88
#define PREVIEW_POPUP_W 192
#define PREVIEW_POPUP_H 128

#define COL_PANEL      0x202020
#define COL_PANEL_FG   0xE8E8E8
#define COL_MENU_BG    0x2C2C2C
#define COL_MENU_FG    0xFFFFFF
#define COL_MENU_HL    0x3A3A3A

#define WALL_TOP       0x303A3E
#define WALL_BOTTOM    0x102140

#define MAX_DESK_FILES   256
#define CLIP_MAX         32

/* 剪贴板：命令栏和右键菜单共用 */
static char g_clip_paths[CLIP_MAX][256];
static int  g_clip_count = 0;
static int  g_clip_cut = 0;

#define ICON_EDIT_MAX    256
#define ICON_CELL_W      80
#define ICON_CELL_H      80
#define ICON_SIZE        48
#define ICON_PAD_X       16
#define ICON_PAD_Y       16

static int g_W, g_H;
static char g_desktop_path[256] = "SYS:\\USERS\\UNKNOWN\\desktop";
int g_inbox_w = -1;
static uint32_t g_tick = 0;

static unsigned int *g_wall_pixels;
static int g_wall_bmp_state = 0;
static unsigned int *g_wall_bmp_cache = NULL;

static char g_wall_bmp_path[256] = "SYS:/SHARE/BACKGROUND.BMP";
static char g_wall_cfg_path[256] = "";
static char g_wall_cfg_seen[256] = "";
static struct shm_hdr *g_wall_hdr;
static char g_wall_shm[16];
static int g_wall_ev = -1;

static unsigned int *g_panel_pixels;
static struct shm_hdr *g_panel_hdr;
static char g_panel_shm[16];
static int g_panel_ev = -1;

static unsigned int *g_menu_pixels;
static struct shm_hdr *g_menu_hdr;
static char g_menu_shm[16];
static int g_menu_ev = -1;
static int g_menu_w, g_menu_h, g_menu_visible;
static int g_volume = 80;
static struct shm_hdr *g_preview_buffer_hdr;
static unsigned int *g_preview_buffer_pixels;
static char g_preview_buffer_shm[16];
static uint32_t g_preview_win_id;
static char g_preview_title[32];
static int g_preview_anchor_x;
static int g_preview_popup_x = -1;
static uint32_t g_taskbar_context_id;
static uint32_t g_preview_close_deadline;
static uint32_t g_pending_taskbar_menu_id;
static int g_pending_taskbar_menu_x;
static char g_icon_edit_targets[ICON_EDIT_MAX][256];
static int g_icon_edit_fallbacks[ICON_EDIT_MAX];
static int g_icon_edit_count;
static char g_icon_edit_base[256];
static struct mui_dialog *g_icon_edit_dialog;
static int g_run_dialog;

struct desktop_win {
    uint32_t id;
    uint32_t minimized;
    char     title[32];
    char     image[32];
};

static struct desktop_win g_win_list[8];
static int g_win_count = 0;

#define WIN_ITEM_X0   64
#define WIN_ITEM_W    100

struct fm_win;

static void spawn_term(int cw, int ch, int x, int y);
static void spawn_term_argv(int cw, int ch, int x, int y,
                            char *const extra[], const char *title);
static void open_source_file(const char *path);
static void open_photo_file(const char *path);
static struct fm_win *open_folder_window(const char *path);
static void desktop_refresh_icons(void);
static void draw_panel(void);
static void toggle_safeguard(void);
static void close_menu_request(void);
static void shm_publish(struct shm_hdr *h);
static void shm_mark_rect(struct shm_hdr *h, int x0, int y0, int x1, int y1);
static void open_context_menu(int x, int y);
static void open_context_item_menu(int file_idx, int x, int y);
static void open_volume_menu(void);
static void draw_volume_region(void);
static void update_volume_display(void);
static int panel_volume_x(void);
static void volume_set_from_x(int x);
static void open_taskbar_preview(uint32_t win_id, int x);
static void open_taskbar_context(uint32_t win_id, int x);
static int open_archive_tool(const char *path);
static int desktop_is_archive_file(const char *path);
static void fm_path_join(const char *dir, const char *name, char *out,
                         int out_size);
static void refresh_all_file_windows(void);
static void fm_run_search(struct fm_win *w, const char *query);
static void fm_hist_push(struct fm_win *w, const char *path);
static int name_has_ext_ci(const char *name, const char *ext);
static int fm_rename_path(const char *src, const char *dst);
static void desktop_sync_dialog_rename(struct mui_dialog *dialog);
static void desktop_open_run_dialog(void);
static int desktop_run_dialog_command(const char *command);
static void begin_icon_edit(struct mui_dialog *dialog, const char *base,
                            char paths[][256], const int *fallbacks, int n);
static int finish_icon_edit(struct mui_dialog *dialog);

static struct fs_entry_info g_files[MAX_DESK_FILES];
static int g_file_count = 0;
static int g_selected_file = -1;
static uint8_t g_sel_mask[MAX_DESK_FILES];
static int g_last_clicked_file = -1;
static uint32_t g_click_tick = 0;
static int g_desk_cols = 1;
static struct mui_dialog g_desk_dialog;
static struct ime_ctx g_desk_ime;

static int desk_sel_count(void) {
    int n = 0;
    for (int i = 0; i < g_file_count; i++)
        if (g_sel_mask[i]) n++;
    return n;
}

static int desk_is_selected(int idx) {
    if (idx < 0 || idx >= g_file_count) return 0;
    return g_sel_mask[idx] != 0;
}

static int desk_sel_first(void) {
    for (int i = 0; i < g_file_count; i++)
        if (g_sel_mask[i]) return i;
    return -1;
}

static void desk_sel_clear(void) {
    memset(g_sel_mask, 0, sizeof(g_sel_mask));
    g_selected_file = -1;
}

static void desk_sel_only(int idx) {
    memset(g_sel_mask, 0, sizeof(g_sel_mask));
    if (idx < 0 || idx >= g_file_count) {
        g_selected_file = -1;
        return;
    }
    g_sel_mask[idx] = 1;
    g_selected_file = idx;
}

static void desk_sel_toggle(int idx) {
    if (idx < 0 || idx >= g_file_count) return;
    g_sel_mask[idx] ^= 1;
    if (g_sel_mask[idx])
        g_selected_file = idx;
    else if (g_selected_file == idx)
        g_selected_file = desk_sel_first();
    if (desk_sel_count() == 0) g_selected_file = -1;
}

static int desk_collect_paths(char paths[][256], int max) {
    int n = 0;
    for (int i = 0; i < g_file_count && n < max; i++) {
        if (!g_sel_mask[i]) continue;
        fm_path_join(g_desktop_path, g_files[i].name, paths[n], 256);
        n++;
    }
    if (n == 0 && g_selected_file >= 0 && g_selected_file < g_file_count) {
        fm_path_join(g_desktop_path, g_files[g_selected_file].name,
                     paths[0], 256);
        n = 1;
    }
    return n;
}

static void calc_desk_cols(void) {
    g_desk_cols = (g_W - 2 * ICON_PAD_X) / ICON_CELL_W;
    if (g_desk_cols < 1) g_desk_cols = 1;
}

static int is_c_source(const char *name) {
    if (!name) return 0;
    size_t len = strlen(name);
    return len > 2 && name[len - 2] == '.' &&
           (name[len - 1] == 'c' || name[len - 1] == 'C');
}

static int desktop_extension_is(const char *path, const char *extension) {
    if (!path || !extension) return 0;
    const char *dot = strrchr(path, '.');
    if (!dot) return 0;
    while (*dot && *extension) {
        char a = *dot++;
        char b = *extension++;
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return 0;
    }
    return *dot == '\0' && *extension == '\0';
}

static int desktop_is_archive_file(const char *path) {
    return desktop_extension_is(path, ".zip") ||
           desktop_extension_is(path, ".7z");
}

static int is_image_file(const char *name) {
    if (!name) return 0;
    size_t len = strlen(name);
    if (len < 4) return 0;
    const char *e = name + len - 4;
    /* .jpg / .png / .gif / .bmp */
    if (e[0] == '.' &&
        (e[1] == 'j' || e[1] == 'J') && (e[2] == 'p' || e[2] == 'P') &&
        (e[3] == 'g' || e[3] == 'G'))
        return 1;
    if (e[0] == '.' &&
        (e[1] == 'p' || e[1] == 'P') && (e[2] == 'n' || e[2] == 'N') &&
        (e[3] == 'g' || e[3] == 'G'))
        return 1;
    if (e[0] == '.' &&
        (e[1] == 'g' || e[1] == 'G') && (e[2] == 'i' || e[2] == 'I') &&
        (e[3] == 'f' || e[3] == 'F'))
        return 1;
    if (e[0] == '.' &&
        (e[1] == 'b' || e[1] == 'B') && (e[2] == 'm' || e[2] == 'M') &&
        (e[3] == 'p' || e[3] == 'P'))
        return 1;
    if (len >= 5 && e[-1] == '.' &&
        (e[0] == 'j' || e[0] == 'J') && (e[1] == 'p' || e[1] == 'P') &&
        (e[2] == 'e' || e[2] == 'E') && (e[3] == 'g' || e[3] == 'G'))
        return 1;
    return 0;
}

static inline unsigned int wall_bg_pixel(int x, int y) {
    if (g_wall_bmp_state == 1 && g_wall_bmp_cache)
        return g_wall_bmp_cache[(size_t)y * g_W + x];
    return gfx_lerp(WALL_TOP, WALL_BOTTOM, y, g_H);
}

static void draw_file_icon(int idx) {
    struct fs_entry_info *f = &g_files[idx];
    int selected = desk_is_selected(idx);

    int col = idx % g_desk_cols;
    int row = idx / g_desk_cols;
    int px = ICON_PAD_X + col * ICON_CELL_W;
    int py = ICON_PAD_Y + row * ICON_CELL_H;

    int ix = px + (ICON_CELL_W - ICON_SIZE) / 2;
    int iy = py;

    for (int j = 0; j < ICON_SIZE; j++) {
        unsigned int *row_p = g_wall_pixels + (iy + j) * g_W + ix;
        for (int i = 0; i < ICON_SIZE; i++)
            row_p[i] = wall_bg_pixel(ix + i, iy + j);
    }

    char icon_path[256];
    fm_path_join(g_desktop_path, f->name, icon_path, sizeof(icon_path));
    int icon_type = f->is_dir ? MUI_LIST_ICON_DIR :
                    (f->is_exec ? MUI_LIST_ICON_EXEC : MUI_LIST_ICON_FILE);
    icon_draw_large_for_path(icon_path, icon_type, g_wall_pixels, g_W, g_H,
                             ix, iy, ICON_SIZE);

    if (selected) {
        unsigned int edge = 0xFFFFFF;
        gfx_fill_rect(g_wall_pixels, g_W, g_H, ix, iy, ICON_SIZE, 1, edge);
        gfx_fill_rect(g_wall_pixels, g_W, g_H, ix, iy + ICON_SIZE - 1, ICON_SIZE, 1, edge);
        gfx_fill_rect(g_wall_pixels, g_W, g_H, ix, iy, 1, ICON_SIZE, edge);
        gfx_fill_rect(g_wall_pixels, g_W, g_H, ix + ICON_SIZE - 1, iy, 1, ICON_SIZE, edge);
    }

    char label[64];
    int n = 0, tw = 0;
    const unsigned char *np = (const unsigned char*)f->name;
    while (*np && n < (int)sizeof(label) - 4) {
        uint32_t cp;
        int clen = ufont_utf8_decode(np, &cp);
        int cw = wm_font_width((int)cp);
        if (!cw) cw = 8;
        if (tw + cw > ICON_CELL_W - 8) break;
        memcpy(label + n, np, clen);
        n += clen;
        tw += cw;
        np += clen;
    }
    label[n] = '\0';

    int ly = iy + ICON_SIZE + 4;
    int tx = px + (ICON_CELL_W - tw) / 2;
    if (tx < px + 2) tx = px + 2;

    if (tw > 0) {
        for (int j = 0; j < 17; j++) {
            int yy = ly + j;
            if (yy < 0 || yy >= g_H) continue;
            unsigned int *row = g_wall_pixels + yy * g_W;
            for (int i = 0; i < tw + 1; i++) {
                int xx = tx + i;
                if (xx < 0 || xx >= g_W) continue;
                row[xx] = wall_bg_pixel(xx, yy);
            }
        }
    }

    gfx_draw_text(g_wall_pixels, g_W, g_H, tx + 1, ly + 1, label,
                  0x000000, GFX_BG_TRANSPARENT);
    gfx_draw_text(g_wall_pixels, g_W, g_H, tx, ly, label,
                  0xFFFFFF, GFX_BG_TRANSPARENT);
}

static void draw_all_files(void) {
    for (int i = 0; i < g_file_count; i++) draw_file_icon(i);
}

static void redraw_selection_changed(const uint8_t *old_sel) {
    int x0 = g_W, y0 = g_H, x1 = 0, y1 = 0;
    int any = 0;

    for (int idx = 0; idx < g_file_count; idx++) {
        if (old_sel[idx] == g_sel_mask[idx]) continue;

        draw_file_icon(idx);

        int cx0 = ICON_PAD_X + (idx % g_desk_cols) * ICON_CELL_W;
        int cy0 = ICON_PAD_Y + (idx / g_desk_cols) * ICON_CELL_H;
        int cx1 = cx0 + ICON_CELL_W;
        int cy1 = cy0 + ICON_SIZE + 24;
        if (!any || cx0 < x0) x0 = cx0;
        if (!any || cy0 < y0) y0 = cy0;
        if (!any || cx1 > x1) x1 = cx1;
        if (!any || cy1 > y1) y1 = cy1;
        any = 1;
    }
    if (!any) return;

    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > g_W) x1 = g_W;
    if (y1 > g_H) y1 = g_H;

    shm_mark_rect(g_wall_hdr, x0, y0, x1, y1);
    shm_publish(g_wall_hdr);
}

#define MAX_FM_WINDOWS 4
#define FM_NAV_H     40              /* 导航栏：后退/前进/上级/刷新 + 地址 + 搜索 */
#define FM_CMD_H     36              /* 命令栏：图标 + 文字按钮 */
#define FM_TOP_BAR_H (FM_NAV_H + FM_CMD_H)
#define FM_ROW_H     30

#define FM_COL_BG        0x202020
#define FM_COL_SIDEBAR   0x1B1B1B
#define FM_COL_TOPBAR    0x202020
#define FM_COL_CARD      0x2B2B2B
#define FM_COL_HOVER     0x2D2D2D
#define FM_COL_SELECT    0x353535
#define FM_COL_ACCENT    0x4CC2FF
#define FM_COL_TEXT      0xF3F3F3
#define FM_COL_TEXT_DIM  0xA0A0A0
#define FM_COL_BORDER    0x333333
#define FM_SIDEBAR_W   168

#define FM_MENU_W       168
#define FM_MENU_ITEM_H  28
#define FM_MENU_PAD     5
#define FM_MENU_MAX_ITEMS 7

#define FM_INPUT_NONE    0
#define FM_INPUT_PATH    1
#define FM_INPUT_NEWDIR  3
#define FM_INPUT_NEWFILE 4
#define FM_INPUT_SEARCH  5

#define FM_SCROLL_W      10

#define FM_NAV_BTN       28
#define FM_NAV_BTN_GAP   4
#define FM_NAV_PAD       8
#define FM_HIST_MAX      16
#define FM_SEARCH_MAX    64

#define FM_CMD_NEW       0
#define FM_CMD_COPY      1
#define FM_CMD_CUT       2
#define FM_CMD_PASTE     3
#define FM_CMD_RENAME    4
#define FM_CMD_DELETE    5
#define FM_CMD_SHARE     6
#define FM_CMD_COUNT     7

#define FM_NAV_DESKTOP  0
#define FM_NAV_PICTURES  1
#define FM_NAV_MUSIC     2
#define FM_NAV_VIDEOS    3
#define FM_NAV_COUNT     5
#define FM_NAV_THISPC    4

struct fm_win {
    int used;
    char path[128];
    unsigned int *pixels;
    struct shm_hdr *hdr;
    int ev;
    char shm_name[16];
    int cw, ch;
    int map_size;

    struct mui_surface surf;
    struct mui_list  list;
    struct mui_scroll scroll;
    struct mui_textbox input_box;
    struct mui_dialog dialog;
    int scroll_dirty;

    int last_click_idx;
    uint32_t last_click_tick;

    int  input_mode;
    char input_prompt[24];
    char status[160];

    int menu_open;
    int menu_target;
    int menu_hover;
    int menu_x, menu_y, menu_w, menu_h;

    int nav_sel;          /* 侧栏选中项 */
    int nav_hover;        /* 侧栏悬停项 */

    char hist[FM_HIST_MAX][128];
    int  hist_n;               /* 历史条目数 */
    int  hist_i;               /* 当前条目下标 */
    int  hist_replay;          /* 1 = 正在回放历史，不再入栈 */
    int  nav_btn_hover;        /* 0..3 = 后退/前进/上级/刷新，-1 = 无 */
    int  cmd_btn_hover;        /* FM_CMD_*，-1 = 无 */
    int  search_mode;          /* 1 = 列表显示搜索结果 */
    int  search_count;
    char search_paths[FM_SEARCH_MAX][256];
    int  search_is_dir[FM_SEARCH_MAX];
    char search_query[64];

    int  esc_state;
    int  esc_len;
    char esc_buf[8];
    int  esc_was_ui;

    int  path_fresh;               /* 1 = 整段全选高亮 */
    int  sel_active;               /* 1 = 有鼠标选中的子选区 */
    int  sel_start;                /* 选区起始 UTF-8 字节偏移 */
    int  sel_end;                  /* 选区结束 UTF-8 字节偏移 */
    int  mouse_sel_dragging;       /* 1 = 鼠标正在拖动选择 */
    int  mouse_sel_anchor;         /* 按下时的锚点（字节偏移） */
    int  mouse_sel_start_x;        /* 按下时的鼠标 x 坐标 */
    int  mouse_sel_fresh_enter;    /* 1 = 本次按下是从非编辑状态进入（首次点击） */

    int drag_candidate;
    int drag_moved;
    int drag_start_x, drag_start_y;
    struct ime_ctx ime;
};

static struct fm_win g_fm_wins[MAX_FM_WINDOWS];
static int g_fm_shm_gen = 0;

static void fm_paint_icon(struct mui_surface *s, int x, int y, int icon) {
    if (icon >= ICON_CUSTOM_BASE) {
        icon_draw_custom(s->pixels, s->w, s->h, x, y, 16, icon);
    } else if (icon == MUI_LIST_ICON_DIR) {
        icon_draw_folder_small(s->pixels, s->w, s->h, x, y);
    } else if (icon == MUI_LIST_ICON_EXEC) {
        icon_draw_exec_small(s->pixels, s->w, s->h, x, y);
    } else {
        icon_draw_file_small(s->pixels, s->w, s->h, x, y);
    }
}

static void draw_fm_menu(struct fm_win *w);

static void fm_setup_surface(struct fm_win *w) {
    w->surf.pixels = w->pixels;
    w->surf.w = w->cw;
    w->surf.h = w->ch;
    w->surf.hdr = w->hdr;
    w->surf.clip_on = 0;
}

static void shm_mark_rect(struct shm_hdr *h, int x0, int y0, int x1, int y1) {
    if (!h || x1 <= x0 || y1 <= y0) return;
    if (h->cur_x0 == SHM_DIRTY_EMPTY || h->cur_x1 <= h->cur_x0) {
        h->cur_x0 = (uint32_t)x0;
        h->cur_y0 = (uint32_t)y0;
        h->cur_x1 = (uint32_t)x1;
        h->cur_y1 = (uint32_t)y1;
    } else {
        if ((uint32_t)x0 < h->cur_x0) h->cur_x0 = (uint32_t)x0;
        if ((uint32_t)y0 < h->cur_y0) h->cur_y0 = (uint32_t)y0;
        if ((uint32_t)x1 > h->cur_x1) h->cur_x1 = (uint32_t)x1;
        if ((uint32_t)y1 > h->cur_y1) h->cur_y1 = (uint32_t)y1;
    }
}

static void shm_publish(struct shm_hdr *h) {
    if (!h) return;
    if (h->cur_x0 == SHM_DIRTY_EMPTY || h->cur_x1 <= h->cur_x0 ||
        h->cur_y1 <= h->cur_y0)
        return;

    if (h->pub_x0 == SHM_DIRTY_EMPTY || h->pub_x1 <= h->pub_x0) {
        h->pub_x0 = h->cur_x0;
        h->pub_y0 = h->cur_y0;
        h->pub_x1 = h->cur_x1;
        h->pub_y1 = h->cur_y1;
        h->counter++;
        h->cur_x0 = SHM_DIRTY_EMPTY;
        h->cur_y0 = 0;
        h->cur_x1 = 0;
        h->cur_y1 = 0;
    }
}

static void fm_publish(struct fm_win *w) {
    if (!w || !w->used || !w->hdr) return;
    shm_publish(w->hdr);
}


static int fm_text_prefix_width(const char *txt, int bytes) {
    int w = 0, n = 0;
    while (*txt && n < bytes) {
        uint32_t cp;
        int clen = ufont_utf8_decode((const unsigned char *)txt, &cp);
        int cw = wm_font_width((int)cp);
        if (!cw) cw = MUI_FONT_W;
        w += cw;
        n += clen;
        txt += clen;
    }
    return w;
}

static int fm_char_index_at(int text_x0, int mx, const char *txt) {
    int char_x = text_x0;
    int byte_off = 0;
    const unsigned char *p = (const unsigned char *)txt;
    while (*p) {
        uint32_t cp;
        int n = ufont_utf8_decode(p, &cp);
        int cw = wm_font_width((int)cp);
        if (!cw) cw = MUI_FONT_W;
        if (mx < char_x + cw / 2) break;
        char_x += cw;
        byte_off += n;
        p += n;
    }
    return byte_off;
}

static void fm_textbox_set_cursor_byte(struct mui_textbox *tb, int target_bytes) {
    mui_textbox_cursor_home(tb);
    const char *txt = mui_textbox_get_text(tb);
    int n = 0;
    while (*txt && n < target_bytes) {
        uint32_t cp;
        int clen = ufont_utf8_decode((const unsigned char *)txt, &cp);
        n += clen;
        txt += clen;
        mui_textbox_move_cursor(tb, 1);
    }
}

/* ---------- 图标 / 圆角 / 按钮几何 ---------- */

static int fm_isqrt(int v) {
    int r = 0;
    while ((r + 1) * (r + 1) <= v) r++;
    return r;
}

/* 圆角矩形填充：四角用 1px 台阶近似（够圆且不用浮点）。 */
static void fm_round_fill(struct mui_surface *s, int x, int y, int w, int h,
                          int r, unsigned int col) {
    if (w <= 0 || h <= 0) return;
    if (r <= 0 || w <= 2 * r || h <= 2 * r) {
        mui_fill(s, x, y, w, h, col);
        return;
    }
    mui_fill(s, x + r, y, w - 2 * r, h, col);
    mui_fill(s, x, y + r, r, h - 2 * r, col);
    mui_fill(s, x + w - r, y + r, r, h - 2 * r, col);
    for (int j = 0; j < r; j++) {
        int k = r - j - 1;
        int inset = r - fm_isqrt(r * r - k * k);
        if (inset >= r) continue;
        mui_fill(s, x + inset, y + j, r - inset, 1, col);
        mui_fill(s, x + w - r + inset, y + j, r - inset, 1, col);
        mui_fill(s, x + inset, y + h - 1 - j, r - inset, 1, col);
        mui_fill(s, x + w - r + inset, y + h - 1 - j, r - inset, 1, col);
    }
}

/* fm_icons.h 里是 0xAARRGGBB；统一走 libdraw 的图像合成，scale 用于灰化。 */
static void fm_blit_icon(struct mui_surface *s, int x, int y,
                         const uint32_t *px, int size, unsigned int scale) {
    struct draw_target t;
    draw_target_init_legacy(&t, s->pixels, s->w, s->h, s->w);
    if (s->clip_on)
        draw_push_clip(&t, s->clip_x0, s->clip_y0, s->clip_x1, s->clip_y1);
    draw_image_argb_alpha(&t, x, y, px, size, size, size, scale);
}

static int fm_nav_btn_x(int idx) {
    return FM_SIDEBAR_W + FM_NAV_PAD + idx * (FM_NAV_BTN + FM_NAV_BTN_GAP);
}

static int fm_nav_btn_at(int mx, int my) {
    if (my < 2 || my >= FM_NAV_H - 2) return -1;
    for (int i = 0; i < 4; i++) {
        int bx = fm_nav_btn_x(i);
        if (mx >= bx && mx < bx + FM_NAV_BTN) return i;
    }
    return -1;
}

static int fm_search_w(struct fm_win *w) {
    int sw = (w->cw - FM_SIDEBAR_W) / 3;
    if (sw < 108) sw = 108;
    if (sw > 190) sw = 190;
    return sw;
}

static void fm_addr_rect(struct fm_win *w, int *x, int *y, int *aw, int *ah) {
    int x0 = fm_nav_btn_x(3) + FM_NAV_BTN + 10;
    int x1 = w->cw - fm_search_w(w) - 20;
    if (x1 - x0 < 60) {
        /* 窗口被压得很窄：地址栏退化成整行，别再和按钮/搜索框挤。 */
        x0 = FM_SIDEBAR_W + 8;
        x1 = w->cw - 8;
        if (x1 - x0 < 40) x1 = x0 + 40;
    }
    *x = x0;
    *y = (FM_NAV_H - 26) / 2;
    *aw = x1 - x0;
    *ah = 26;
}

static void fm_search_rect(struct fm_win *w, int *x, int *y, int *sw, int *sh) {
    int width = fm_search_w(w);
    *x = w->cw - width - 10;
    *y = (FM_NAV_H - 26) / 2;
    *sw = width;
    *sh = 26;
}

static const char *fm_cmd_label(int idx) {
    switch (idx) {
        case FM_CMD_NEW:    return "\xE6\x96\xB0\xE5\xBB\xBA";              /* 新建 */
        case FM_CMD_COPY:   return "\xE5\xA4\x8D\xE5\x88\xB6";              /* 复制 */
        case FM_CMD_CUT:    return "\xE5\x89\xAA\xE5\x88\x87";              /* 剪切 */
        case FM_CMD_PASTE:  return "\xE7\xB2\x98\xE8\xB4\xB4";              /* 粘贴 */
        case FM_CMD_RENAME: return "\xE9\x87\x8D\xE5\x91\xBD\xE5\x90\x8D";  /* 重命名 */
        case FM_CMD_DELETE: return "\xE5\x88\xA0\xE9\x99\xA4";              /* 删除 */
        case FM_CMD_SHARE:  return "\xE5\x85\xB1\xE4\xBA\xAB";              /* 共享 */
        default: return "";
    }
}

static const uint32_t *fm_cmd_icon(int idx) {
    switch (idx) {
        case FM_CMD_NEW:    return fm_icon_new;
        case FM_CMD_COPY:   return fm_icon_copy;
        case FM_CMD_CUT:    return fm_icon_cut;
        case FM_CMD_PASTE:  return fm_icon_paste;
        case FM_CMD_RENAME: return fm_icon_rename;
        case FM_CMD_DELETE: return fm_icon_delete;
        default:            return fm_icon_share;
    }
}

/* 按钮宽度：左 8 + 图标 16 + 间距 5 + 文字 + 右 8 */
#define FM_CMD_ICON_W  (8 + 16 + 5)
#define FM_CMD_PAD_R   8
#define FM_CMD_GAP     6

/* 宽度够就图标 + 文字，不够就只留图标（窄窗口）。 */
static int fm_cmd_labels_fit(struct fm_win *w) {
    int need = FM_SIDEBAR_W + 8;
    for (int i = 0; i < FM_CMD_COUNT; i++)
        need += FM_CMD_ICON_W + mui_text_width(fm_cmd_label(i)) +
                FM_CMD_PAD_R + FM_CMD_GAP;
    return need <= w->cw;
}

static int fm_cmd_btn_w(struct fm_win *w, int idx) {
    if (!fm_cmd_labels_fit(w)) return 30;
    return FM_CMD_ICON_W + mui_text_width(fm_cmd_label(idx)) + FM_CMD_PAD_R;
}

static void fm_cmd_btn_rect(struct fm_win *w, int idx, int *x, int *y,
                            int *bw, int *bh) {
    int labels = fm_cmd_labels_fit(w);
    int cx = FM_SIDEBAR_W + 8;
    for (int i = 0; i < idx; i++)
        cx += (labels ? (FM_CMD_ICON_W + mui_text_width(fm_cmd_label(i)) +
                         FM_CMD_PAD_R)
                      : 30) + FM_CMD_GAP;
    *x = cx;
    *y = FM_NAV_H + 4;
    *bw = fm_cmd_btn_w(w, idx);
    *bh = FM_CMD_H - 8;
}

static int fm_cmd_btn_at(struct fm_win *w, int mx, int my) {
    if (my < FM_NAV_H || my >= FM_TOP_BAR_H) return -1;
    for (int i = 0; i < FM_CMD_COUNT; i++) {
        int x, y, bw, bh;
        fm_cmd_btn_rect(w, i, &x, &y, &bw, &bh);
        if (mx >= x && mx < x + bw && my >= y && my < y + bh) return i;
    }
    return -1;
}

/* 命令栏按钮当前是否可用（决定是否灰化）。 */
static int fm_cmd_enabled(struct fm_win *w, int idx) {
    int sel = mui_list_selected_count(&w->list);
    switch (idx) {
        case FM_CMD_NEW:    return 1;
        case FM_CMD_PASTE:  return g_clip_count > 0;
        case FM_CMD_COPY:
        case FM_CMD_CUT:    return sel > 0;
        case FM_CMD_RENAME:
        case FM_CMD_DELETE:
        case FM_CMD_SHARE:  return sel > 0;
        default: return 1;
    }
}

/* 在卡片里画地址/搜索输入框（含全选高亮与插入光标）。 */
static void fm_draw_input(struct fm_win *w, int x, int y, int width, int height) {
    struct mui_surface *s = &w->surf;
    int prompt_w = mui_text_width(w->input_prompt);
    int px = x + prompt_w;
    int tw = width - prompt_w;
    if (tw < MUI_FONT_W * 2) return;

    mui_clip_set(s, x, y, x + width, y + height);
    if (prompt_w > 0)
        mui_text(s, x, y + (height - MUI_FONT_H) / 2, w->input_prompt,
                 FM_COL_TEXT, FM_COL_CARD);

    w->input_box.base.w = tw;
    w->input_box.base.h = height;

    int has_sel = (w->path_fresh ||
                   (w->sel_active && w->sel_start != w->sel_end));
    if (!has_sel) {
        w->input_box.base.focused = 1;
        w->input_box.base.dirty = 1;
        w->input_box.base.x = px;
        w->input_box.base.y = y + 1;
        mui_widget_paint(&w->input_box.base, s, px, y + 1);
        mui_clip_reset(s);
        return;
    }

    const char *txt = mui_textbox_get_text(&w->input_box);
    int sel_a, sel_b;
    if (w->path_fresh) {
        sel_a = 0;
        sel_b = (int)strlen(txt);
    } else {
        sel_a = w->sel_start;
        sel_b = w->sel_end;
        if (sel_a > sel_b) { int t = sel_a; sel_a = sel_b; sel_b = t; }
    }

    int ty = y + (height - MUI_FONT_H) / 2;
    mui_text(s, px, ty, txt, FM_COL_TEXT, FM_COL_CARD);

    int cx0 = px + fm_text_prefix_width(txt, sel_a);
    int cx1 = px + fm_text_prefix_width(txt, sel_b);
    if (cx1 > cx0) {
        mui_fill(s, cx0, y + 3, cx1 - cx0, height - 6, 0x2A5A7A);
        mui_clip_set(s, cx0, y + 3, cx1, y + height - 3);
        mui_text(s, px, ty, txt, 0xFFFFFF, 0x2A5A7A);
        mui_clip_set(s, x, y, x + width, y + height);
    }
    if (cx1 + 2 < px + tw)
        mui_fill(s, cx1, y + 4, 2, height - 8, FM_COL_TEXT);
    mui_clip_reset(s);
}

static void fm_paint_topbar(struct fm_win *w) {
    struct mui_surface *s = &w->surf;
    int x0 = FM_SIDEBAR_W;
    int cw = w->cw - x0;
    if (cw <= 0) return;

    mui_clip_set(s, x0, 0, w->cw, FM_TOP_BAR_H);
    mui_fill(s, x0, 0, cw, FM_TOP_BAR_H, FM_COL_TOPBAR);
    mui_fill(s, x0, FM_NAV_H - 1, cw, 1, FM_COL_BORDER);
    mui_fill(s, x0, FM_TOP_BAR_H - 1, cw, 1, FM_COL_BORDER);

    /* 导航按钮：后退 / 前进 / 上一级 / 刷新 */
    static const uint32_t *const nav_icons[4] = {
        fm_icon_back, fm_icon_forward, fm_icon_up, fm_icon_refresh
    };
    int disabled[4];
    disabled[0] = !(w->hist_i > 0);
    disabled[1] = !(w->hist_i + 1 < w->hist_n);
    disabled[2] = (strcmp(w->path, "SYS:\\") == 0) || (strlen(w->path) <= 4);
    disabled[3] = 0;

    for (int i = 0; i < 4; i++) {
        int bx = fm_nav_btn_x(i);
        int by = (FM_NAV_H - FM_NAV_BTN) / 2;
        if (w->nav_btn_hover == i && !disabled[i])
            fm_round_fill(s, bx, by, FM_NAV_BTN, FM_NAV_BTN, 5, FM_COL_HOVER);
        fm_blit_icon(s, bx + (FM_NAV_BTN - FM_ICON_SIZE) / 2,
                     by + (FM_NAV_BTN - FM_ICON_SIZE) / 2,
                     nav_icons[i], FM_ICON_SIZE, disabled[i] ? 80 : 255);
    }

    /* 地址栏 / 状态 / 路径编辑 */
    int ax, ay, aw, ah;
    fm_addr_rect(w, &ax, &ay, &aw, &ah);
    fm_round_fill(s, ax, ay, aw, ah, 6, FM_COL_CARD);

    if (w->status[0] && w->input_mode == FM_INPUT_NONE) {
        mui_clip_set(s, ax + 2, ay, ax + aw - 2, ay + ah);
        mui_text(s, ax + 10, ay + (ah - MUI_FONT_H) / 2, w->status,
                 0xFFC040, FM_COL_CARD);
        mui_clip_reset(s);
        mui_clip_set(s, x0, 0, w->cw, FM_TOP_BAR_H);
    } else if (w->input_mode == FM_INPUT_PATH ||
               w->input_mode == FM_INPUT_NEWDIR ||
               w->input_mode == FM_INPUT_NEWFILE) {
        fm_draw_input(w, ax + 10, ay, aw - 20, ah);
    } else {
        /* 面包屑式路径：太长就显示尾部 */
        const char *show = w->path;
        int avail = aw - 20;
        if (mui_text_width(show) > avail) {
            int blen = (int)strlen(show);
            int cut = 0;
            while (cut < blen && mui_text_width(show + cut) > avail - 3) cut++;
            show = show + cut;
        }
        mui_clip_set(s, ax + 4, ay, ax + aw - 4, ay + ah);
        mui_text(s, ax + 10, ay + (ah - MUI_FONT_H) / 2, show,
                 FM_COL_TEXT_DIM, FM_COL_CARD);
        mui_clip_reset(s);
    }

    /* 搜索框 */
    int sx, sy, sw, sh;
    fm_search_rect(w, &sx, &sy, &sw, &sh);
    fm_round_fill(s, sx, sy, sw, sh, 6, FM_COL_CARD);
    fm_blit_icon(s, sx + 8, sy + (sh - FM_ICON_SIZE) / 2,
                 fm_icon_search, FM_ICON_SIZE, w->search_mode ? 255 : 190);

    if (w->input_mode == FM_INPUT_SEARCH) {
        fm_draw_input(w, sx + 8 + FM_ICON_SIZE + 6, sy,
                      sw - (8 + FM_ICON_SIZE + 6) - 8, sh);
    } else {
        const char *txt = w->search_mode && w->search_query[0]
                          ? w->search_query
                          : "\xE6\x90\x9C\xE7\xB4\xA2";          /* 搜索 */
        unsigned int col = (w->search_mode && w->search_query[0])
                           ? FM_COL_TEXT : FM_COL_TEXT_DIM;
        mui_clip_set(s, sx + FM_ICON_SIZE + 12, sy,
                     sx + sw - (w->search_mode ? 24 : 8), sy + sh);
        mui_text(s, sx + 8 + FM_ICON_SIZE + 6, sy + (sh - MUI_FONT_H) / 2,
                 txt, col, FM_COL_CARD);
        mui_clip_reset(s);
        /* 搜索中：右侧一个清除按钮 */
        if (w->search_mode) {
            int cx = sx + sw - 16, cy = sy + sh / 2;
            for (int k = 0; k < 6; k++) {
                mui_fill(s, cx + k, cy - 3 + k, 1, 1, FM_COL_TEXT_DIM);
                mui_fill(s, cx + 5 - k, cy - 3 + k, 1, 1, FM_COL_TEXT_DIM);
            }
        }
    }

    /* 命令栏 */
    int labels = fm_cmd_labels_fit(w);
    for (int i = 0; i < FM_CMD_COUNT; i++) {
        int bx, by, bw, bh;
        fm_cmd_btn_rect(w, i, &bx, &by, &bw, &bh);
        int enabled = fm_cmd_enabled(w, i);
        unsigned int bg = (w->cmd_btn_hover == i && enabled)
                          ? FM_COL_HOVER : FM_COL_TOPBAR;
        if (w->cmd_btn_hover == i && enabled)
            fm_round_fill(s, bx, by, bw, bh, 5, bg);
        fm_blit_icon(s, bx + 8, by + (bh - FM_ICON_SIZE) / 2,
                     fm_cmd_icon(i), FM_ICON_SIZE, enabled ? 255 : 80);
        if (labels)
            mui_text(s, bx + 8 + 16 + 5, by + (bh - MUI_FONT_H) / 2,
                     fm_cmd_label(i), enabled ? FM_COL_TEXT : FM_COL_TEXT_DIM, bg);
    }

    mui_clip_reset(s);
}

/* 侧栏快速访问 */
static const char *fm_nav_label(int i) {
    switch (i) {
        case FM_NAV_DESKTOP:  return "\xE6\xA1\x8C\xE9\x9D\xA2";       /* 桌面 */
        case FM_NAV_PICTURES: return "\xE5\x9B\xBE\xE7\x89\x87";       /* 图片 */
        case FM_NAV_MUSIC:    return "\xE9\x9F\xB3\xE4\xB9\x90";       /* 音乐 */
        case FM_NAV_VIDEOS:   return "\xE8\xA7\x86\xE9\xA2\x91";       /* 视频 */
        case FM_NAV_THISPC:   return "\xE6\xAD\xA4\xE7\x94\xB5\xE8\x84\x91"; /* 此电脑 */
        default: return "";
    }
}

static void fm_nav_dir(struct fm_win *w, int i, char *out, int out_sz) {
    const char *base = getenv("USERPROFILE");
    char def[128];
    if (!base || !base[0]) {
        snprintf(def, sizeof(def), "SYS:\\USERS\\%s", "test");
        base = def;
    }
    switch (i) {
        case FM_NAV_PICTURES:
            snprintf(out, out_sz, "%s\\PICTURES", base); break;
        case FM_NAV_MUSIC:
            snprintf(out, out_sz, "%s\\MUSIC", base); break;
        case FM_NAV_VIDEOS:
            snprintf(out, out_sz, "%s\\VIDEOS", base); break;
        case FM_NAV_THISPC:
            snprintf(out, out_sz, "SYS:\\"); break;
        default:
            strncpy(out, g_desktop_path, out_sz - 1);
            out[out_sz - 1] = '\0';
            break;
    }
}

static void fm_paint_sidebar(struct fm_win *w) {
    struct mui_surface *s = &w->surf;
    mui_clip_set(s, 0, 0, FM_SIDEBAR_W, w->ch);
    mui_fill(s, 0, 0, FM_SIDEBAR_W, w->ch, FM_COL_SIDEBAR);
    mui_fill(s, FM_SIDEBAR_W - 1, 0, 1, w->ch, FM_COL_BORDER);

    mui_text(s, 16, 14, "\xE5\xBF\xAB\xE9\x80\x9F\xE8\xAE\xBF\xE9\x97\xAE",
             FM_COL_TEXT_DIM, FM_COL_SIDEBAR);   /* 快速访问 */

    for (int i = 0; i < FM_NAV_COUNT; i++) {
        int ry = 44 + i * 34;
        int sel = (w->nav_sel == i);
        int hover = (w->nav_hover == i);
        unsigned int bg = sel ? FM_COL_SELECT : (hover ? FM_COL_HOVER : FM_COL_SIDEBAR);
        if (sel || hover) {
            fm_round_fill(s, 8, ry, FM_SIDEBAR_W - 16, 28, 5,
                          sel ? FM_COL_SELECT : FM_COL_HOVER);
            if (sel) mui_fill(s, 8, ry + 7, 3, 14, FM_COL_ACCENT);
        }
        fm_blit_icon(s, 18, ry + 6,
                     i == FM_NAV_THISPC ? fm_icon_monitor : fm_icon_folder,
                     FM_ICON_SIZE, sel ? 255 : 220);
        mui_text(s, 42, ry + (28 - MUI_FONT_H) / 2, fm_nav_label(i),
                 sel ? FM_COL_TEXT : FM_COL_TEXT_DIM, bg);
    }
    mui_clip_reset(s);
}

static int fm_nav_hit(struct fm_win *w, int mx, int my) {
    if (mx < 8 || mx >= FM_SIDEBAR_W - 8) return -1;
    for (int i = 0; i < FM_NAV_COUNT; i++) {
        int ry = 44 + i * 34;
        if (my >= ry && my < ry + 28) return i;
    }
    return -1;
}

static void fm_sync_scroll_value(struct fm_win *w) {
    int max = mui_scroll_max_value(&w->scroll);
    if (w->list.top < 0) w->list.top = 0;
    if (w->list.top > max) w->list.top = max;
    w->scroll.value = w->list.top;
    w->scroll.base.dirty = 1;
}

static void fm_sync_scroll(struct fm_win *w) {
    int main_x = FM_SIDEBAR_W;
    int main_w = w->cw - FM_SIDEBAR_W;
    w->list.base.x = main_x;
    w->list.base.y = FM_TOP_BAR_H;
    w->list.base.w = main_w - FM_SCROLL_W;
    w->list.base.h = w->ch - FM_TOP_BAR_H;
    w->scroll.base.x = w->cw - FM_SCROLL_W;
    w->scroll.base.y = FM_TOP_BAR_H;
    w->scroll.base.w = FM_SCROLL_W;
    w->scroll.base.h = w->ch - FM_TOP_BAR_H;
    if (w->scroll.base.h < 4) w->scroll.base.h = 4;

    int visible = w->scroll.base.h / FM_ROW_H;
    if (visible < 1) visible = 1;
    mui_scroll_set_range(&w->scroll, w->list.count, visible);
    fm_sync_scroll_value(w);
}

static void fm_scroll_on_change(struct mui_scroll *s) {
    struct fm_win *w = (struct fm_win*)s->base.user;
    if (!w) return;
    w->list.top = s->value;
    w->scroll_dirty = 1;
}

static void fm_paint_list(struct fm_win *w) {
    w->list.base.w = w->cw - FM_SIDEBAR_W - FM_SCROLL_W;
    w->list.base.h = w->ch - FM_TOP_BAR_H;

    mui_clip_set(&w->surf, FM_SIDEBAR_W, FM_TOP_BAR_H,
                 w->cw - FM_SCROLL_W, w->ch);
    mui_list_paint(&w->list, &w->surf, FM_SIDEBAR_W, FM_TOP_BAR_H);
    mui_clip_reset(&w->surf);
}

static void fm_paint_row(struct fm_win *w, int idx) {
    w->list.base.w = w->cw - FM_SIDEBAR_W - FM_SCROLL_W;
    w->list.base.h = w->ch - FM_TOP_BAR_H;

    mui_clip_set(&w->surf, FM_SIDEBAR_W, FM_TOP_BAR_H,
                 w->cw - FM_SCROLL_W, w->ch);
    mui_list_paint_row(&w->list, &w->surf, FM_SIDEBAR_W, FM_TOP_BAR_H, idx);
    mui_clip_reset(&w->surf);
}

static void fm_paint_scroll(struct fm_win *w) {
    w->scroll.base.dirty = 1;
    mui_clip_set(&w->surf, w->scroll.base.x, w->scroll.base.y,
                 w->scroll.base.w, w->scroll.base.h);
    mui_widget_paint(&w->scroll.base, &w->surf,
                     w->scroll.base.x, w->scroll.base.y);
    mui_clip_reset(&w->surf);
}

static void fm_paint_dialog(struct fm_win *w) {
    if (w->dialog.active)
        mui_dialog_paint(&w->dialog, &w->surf, w->cw, w->ch);
}

static void fm_redraw(struct fm_win *w) {
    fm_setup_surface(w);
    mui_fill(&w->surf, 0, 0, w->cw, w->ch, FM_COL_BG);
    fm_paint_sidebar(w);
    fm_paint_topbar(w);
    fm_paint_list(w);
    fm_paint_scroll(w);
    if (w->menu_open) draw_fm_menu(w);
    fm_paint_dialog(w);
    fm_publish(w);
}

static void fm_redraw_topbar(struct fm_win *w) {
    fm_setup_surface(w);
    fm_paint_sidebar(w);
    fm_paint_topbar(w);
    fm_publish(w);
}

static void fm_redraw_hover(struct fm_win *w, int old_idx, int new_idx) {
    fm_setup_surface(w);
    if (old_idx >= 0) fm_paint_row(w, old_idx);
    if (new_idx >= 0) fm_paint_row(w, new_idx);
    fm_publish(w);
}

static void fm_redraw_menu(struct fm_win *w) {
    fm_setup_surface(w);
    draw_fm_menu(w);
    fm_publish(w);
}

static void fm_redraw_scroll(struct fm_win *w) {
    fm_setup_surface(w);
    fm_paint_list(w);
    fm_paint_scroll(w);
    fm_publish(w);
}

/* spawn 之后立刻释放父进程侧句柄。proc_handle 表只有 8 个槽
 * （PROC_MAX_HANDLES），desktop 之前每次 spawn 都不关，开过几次应用后
 * 整个桌面就再也拉不起新进程（设置/控件库点击无反应）。 */
static int spawn_and_close(const char *path, char *const argv[],
                           struct spawn_params *sp) {
    int h = proc_spawn(path, argv, sp);
    if (h >= 0) proc_close(h);
    return h;
}

static int exec_elf(const char *path) {
    if (!path || !path[0]) return -1;

    if (strstr(path, "shell") != NULL || strstr(path, "SHELL") != NULL) {
        spawn_term(600, 400, 200, 100);
        return 0;
    }

    char *argv[] = { (char*)path, NULL };
    struct spawn_params sp = {
        .size = sizeof(sp),
        .in_fd = SPAWN_FD_INHERIT,
        .out_fd = SPAWN_FD_INHERIT,
        .err_fd = SPAWN_FD_INHERIT,
        .in_pipe = -1, .out_pipe = -1, .err_pipe = -1,
        .in_pty = -1, .out_pty = -1, .err_pty = -1,
        .flags = 0, .envp = (uint32_t)environ, .out_pid = 0,
        .child_class = CLASS_USER,
        .child_caps = 0,
    };
    return spawn_and_close(path, argv, &sp);
}

static void fm_path_join(const char *dir, const char *name, char *out, int out_size) {
    int len = strlen(dir);
    if (len > 0 && dir[len - 1] == '\\')
        snprintf(out, out_size, "%s%s", dir, name);
    else
        snprintf(out, out_size, "%s\\%s", dir, name);
}

static int fm_rename_path(const char *src, const char *dst) {
    int result = fs_rename(src, dst);
    if (result >= 0 && icon_catalog_rebase_path(src, dst) < 0)
        dprintf(2, "desktop: icon mapping could not be saved after move\n");
    return result;
}

static void desktop_sync_dialog_rename(struct mui_dialog *dialog) {
    if (!dialog || dialog->text_only || dialog->result <= 0) return;
    const char *new_name = mui_textbox_get_text(&dialog->input);
    if (!new_name || !new_name[0] || strcmp(dialog->old_name, new_name) == 0)
        return;
    char old_path[256], new_path[256];
    fm_path_join(dialog->dir, dialog->old_name, old_path, sizeof(old_path));
    fm_path_join(dialog->dir, new_name, new_path, sizeof(new_path));
    if (icon_catalog_rebase_path(old_path, new_path) < 0)
        dprintf(2, "desktop: icon mapping could not be saved after rename\n");
}

static int desktop_run_dialog_command(const char *command) {
    if (!command) return -1;
    while (*command == ' ' || *command == '\t') command++;
    size_t len = strlen(command);
    while (len && (command[len - 1] == ' ' || command[len - 1] == '\t'))
        len--;
    if (!len || len >= 240) return -1;

    char path[256];
    char input[240];
    memcpy(input, command, len);
    input[len] = '\0';
    if (strchr(input, ':')) {
        strncpy(path, input, sizeof(path) - 1);
        path[sizeof(path) - 1] = '\0';
    } else if (input[0] == '\\' || input[0] == '/') {
        if (snprintf(path, sizeof(path), "SYS:%s", input) >=
            (int)sizeof(path))
            return -1;
    } else {
        /* 桌面 Run 对话框也遵循 HeliumOS 的应用搜索目录。 */
        static const char *const dirs[] = {
            "SYS:\\SYSTEM\\BIN", "SYS:\\SYSTEM\\TOOLS",
            "SYS:\\APPS", "SYS:\\SYSTEM\\DEV", NULL
        };
        path[0] = '\0';
        for (int i = 0; dirs[i]; i++) {
            char candidate[256];
            if (snprintf(candidate, sizeof(candidate), "%s\\%s",
                         dirs[i], input) >= (int)sizeof(candidate))
                continue;
            int fd = fs_open(candidate, FS_O_RDONLY);
            if (fd >= 0) {
                fs_close(fd);
                strncpy(path, candidate, sizeof(path) - 1);
                path[sizeof(path) - 1] = '\0';
                break;
            }
        }
        if (!path[0] &&
            snprintf(path, sizeof(path), "SYS:\\%s", input) >=
            (int)sizeof(path))
            return -1;
    }
    for (char *p = path; *p; p++)
        if (*p == '/') *p = '\\';
    return exec_elf(path);
}

static const char *fm_path_base(const char *path) {
    const char *base = path;
    for (const char *p = path; *p; p++) {
        if (*p == '\\') base = p + 1;
    }
    return base;
}

static void fm_path_parent(const char *path, char *out, int out_size) {
    int i = (int)strlen(path) - 1;
    while (i > 0 && path[i] == '\\') i--;
    while (i >= 0 && path[i] != '\\') i--;
    if (i < 0) {
        snprintf(out, out_size, "SYS:\\");
        return;
    }
    int n = i + 1;
    if (n >= out_size) n = out_size - 1;
    memcpy(out, path, n);
    out[n] = '\0';
}

static void fm_item_path(struct fm_win *w, int idx, char *out, int out_size) {
    /* 搜索结果里存的是绝对路径（来自不同目录），其它情况按当前目录拼。 */
    if (w->search_mode && idx >= 0 && idx < w->search_count) {
        strncpy(out, w->search_paths[idx], out_size - 1);
        out[out_size - 1] = '\0';
        return;
    }
    fm_path_join(w->path, w->list.items[idx].text, out, out_size);
}

static int fm_path_is_inside(const char *path, const char *dir) {
    int n = strlen(dir);
    if (n == 0) return 0;
    if (strncmp(path, dir, n) != 0) return 0;
    return path[n] == '\\';
}

static int fm_path_exists(const char *path) {
    int fd = fs_open(path, FS_O_RDONLY);
    if (fd >= 0) { fs_close(fd); return 1; }
    int d = fs_opendir(path);
    if (d >= 0) { fs_closedir(d); return 1; }
    return 0;
}

static void fm_unique_path(const char *dir, const char *name, char *out, int out_size) {
    fm_path_join(dir, name, out, out_size);
    if (!fm_path_exists(out)) return;

    const char *dot = NULL;
    for (const char *p = name; *p; p++) {
        if (*p == '.') dot = p;
    }
    int stem = dot ? (int)(dot - name) : (int)strlen(name);
    if (stem > 48) stem = 48;
    char base[64];
    memcpy(base, name, stem);
    base[stem] = '\0';

    for (int n = 1; n < 1000; n++) {
        char cand[96];
        if (dot)
            snprintf(cand, sizeof(cand), "%s_%d%s", base, n, dot);
        else
            snprintf(cand, sizeof(cand), "%s_%d", base, n);
        fm_path_join(dir, cand, out, out_size);
        if (!fm_path_exists(out)) return;
    }
}

static int fm_remove_recursive(const char *path) {
    int d = fs_opendir(path);
    if (d < 0) return fs_unlink(path);
    fs_closedir(d);

    for (int guard = 0; guard < 4096; guard++) {
        d = fs_opendir(path);
        if (d < 0) break;

        char child[256];
        int found = 0;
        struct dirent ent;
        for (;;) {
            memset(&ent, 0, sizeof(ent));
            int rc = fs_readdir(d, &ent);
            if (rc < 0 || ent.name[0] == '\0') break;
            if (strcmp(ent.name, ".") == 0 || strcmp(ent.name, "..") == 0) continue;
            fm_path_join(path, ent.name, child, sizeof(child));
            found = 1;
            break;
        }
        fs_closedir(d);
        if (!found) break;
        if (fm_remove_recursive(child) < 0) return -1;
    }
    return fs_rmdir(path);
}

static int fm_copy_file(const char *src, const char *dst) {
    int in = fs_open(src, FS_O_RDONLY);
    if (in < 0) return in;
    int out = fs_open(dst, FS_O_WRONLY | FS_O_CREAT | FS_O_TRUNC);
    if (out < 0) { fs_close(in); return out; }

    char buf[256];
    int ret = 0;
    for (;;) {
        int n = fs_read(in, buf, sizeof(buf));
        if (n < 0) { ret = n; break; }
        if (n == 0) break;
        int wn = fs_write(out, buf, n);
        if (wn != n) { ret = (wn < 0) ? wn : -1; break; }
    }
    fs_close(in);
    fs_close(out);
    return ret;
}

static int fm_copy_recursive(const char *src, const char *dst) {
    int d = fs_opendir(src);
    if (d < 0) return fm_copy_file(src, dst);

    int r = fs_mkdir(dst);
    if (r < 0) { fs_closedir(d); return r; }

    struct dirent ent;
    for (;;) {
        memset(&ent, 0, sizeof(ent));
        int rc = fs_readdir(d, &ent);
        if (rc < 0 || ent.name[0] == '\0') break;
        if (strcmp(ent.name, ".") == 0 || strcmp(ent.name, "..") == 0) continue;
        char s[256], t[256];
        fm_path_join(src, ent.name, s, sizeof(s));
        fm_path_join(dst, ent.name, t, sizeof(t));
        fm_copy_recursive(s, t);
    }
    fs_closedir(d);
    return 0;
}

static int fm_collect_selection(struct fm_win *w, char paths[][256], int max) {
    int n = 0;
    for (int i = 0; i < w->list.count && n < max; i++) {
        if (w->list.selected[i]) {
            fm_item_path(w, i, paths[n], 256);
            n++;
        }
    }
    if (n == 0 && w->list.cursor >= 0 && w->list.cursor < w->list.count) {
        fm_item_path(w, w->list.cursor, paths[0], 256);
        n = 1;
    }
    return n;
}

static int fm_menu_count(struct fm_win *w) {
    if (w->menu_target < 0) return 4;
    if (mui_list_selected_count(&w->list) > 1) return 4;
    int idx = w->menu_target;
    if (idx >= 0 && idx < w->list.count &&
        w->list.items[idx].icon == MUI_LIST_ICON_FILE)
        return is_c_source(w->list.items[idx].text) ? 7 : 6;
    return 5;
}

static const char *fm_menu_label(struct fm_win *w, int i) {
    static const char *bg_labels[FM_MENU_MAX_ITEMS]   = { "\xE5\x88\xB7\xE6\x96\xB0", "\xE7\xB2\x98\xE8\xB4\xB4", "\xE6\x96\xB0\xE5\xBB\xBA\xE6\x96\x87\xE4\xBB\xB6\xE5\xA4\xB9", "\xE6\x96\xB0\xE5\xBB\xBA\x20\x43\x20\xE6\xBA\x90\xE6\x96\x87\xE4\xBB\xB6", NULL };
    static const char *item_labels[FM_MENU_MAX_ITEMS] = {
        "\xE5\xA4\x8D\xE5\x88\xB6", "\xE5\x89\xAA\xE5\x88\x87",
        "\xE5\x88\xA0\xE9\x99\xA4", "\xE9\x87\x8D\xE5\x91\xBD\xE5\x90\x8D",
        "7-Zip", "\xE7\xBC\x96\xE8\xAF\x91", "\xE4\xBF\xAE\xE6\x94\xB9\xE5\x9B\xBE\xE6\xA0\x87"
    };
    if (w->menu_target >= 0) {
        int idx = w->menu_target;
        int selected = mui_list_selected_count(&w->list);
        if (selected > 1 && i == 3)
            return "\xE4\xBF\xAE\xE6\x94\xB9\xE5\x9B\xBE\xE6\xA0\x87";
        if (idx >= 0 && idx < w->list.count) {
            int file = w->list.items[idx].icon == MUI_LIST_ICON_FILE;
            int source = file && is_c_source(w->list.items[idx].text);
            int icon_item = source ? 6 : (file ? 5 : 4);
            if (i == icon_item)
                return "\xE4\xBF\xAE\xE6\x94\xB9\xE5\x9B\xBE\xE6\xA0\x87";
        }
    }
    if (w->menu_target >= 0 && i == 4 &&
        w->menu_target < w->list.count)
        return desktop_is_archive_file(w->list.items[w->menu_target].text)
            ? "Open in 7-Zip" : "Compress (7-Zip)";
    return (w->menu_target >= 0) ? item_labels[i] : bg_labels[i];
}

static void draw_fm_menu(struct fm_win *w) {
    struct mui_surface *s = &w->surf;
    mui_clip_set(s, w->menu_x, w->menu_y, w->menu_w, w->menu_h);

    mui_fill(s, w->menu_x, w->menu_y, w->menu_w, w->menu_h, FM_COL_CARD);
    mui_border(s, w->menu_x, w->menu_y, w->menu_w, w->menu_h, FM_COL_BORDER);

    int count = fm_menu_count(w);
    for (int i = 0; i < count; i++) {
        int y = w->menu_y + FM_MENU_PAD + i * FM_MENU_ITEM_H;
        unsigned int bg = (i == w->menu_hover) ? 0x2F4F63 : FM_COL_CARD;
        if (i == w->menu_hover)
            mui_fill(s, w->menu_x + 4, y, w->menu_w - 8, FM_MENU_ITEM_H, bg);
        mui_text(s, w->menu_x + 12, y + (FM_MENU_ITEM_H - MUI_FONT_H) / 2,
                 fm_menu_label(w, i), FM_COL_TEXT, bg);
    }

    mui_clip_reset(s);
}

static void fm_open_menu(struct fm_win *w, int target, int mx, int my) {
    w->menu_open   = 1;
    w->menu_target = target;
    w->menu_hover  = -1;
    w->menu_w      = FM_MENU_W;
    w->menu_h      = fm_menu_count(w) * FM_MENU_ITEM_H + 2 * FM_MENU_PAD;

    if (mx + w->menu_w > w->cw) mx = w->cw - w->menu_w;
    if (my + w->menu_h > w->ch) my = w->ch - w->menu_h;
    if (mx < 0) mx = 0;
    if (my < 0) my = 0;
    w->menu_x = mx;
    w->menu_y = my;
    fm_redraw(w);
}

static int fm_menu_hit(struct fm_win *w, int mx, int my) {
    if (!w->menu_open) return -1;
    if (mx < w->menu_x || mx >= w->menu_x + w->menu_w) return -1;
    if (my < w->menu_y || my >= w->menu_y + w->menu_h) return -1;
    int rel = my - w->menu_y - FM_MENU_PAD;
    if (rel < 0) return -1;
    int i = rel / FM_MENU_ITEM_H;
    if (i < 0 || i >= fm_menu_count(w)) return -1;
    return i;
}

static void fm_input_reset(struct fm_win *w) {
    w->input_mode   = FM_INPUT_NONE;
    w->input_prompt[0] = '\0';
    w->input_box.base.focused = 0;
    w->path_fresh = 0;
    w->sel_active = 0;
    w->mouse_sel_dragging = 0;
    w->mouse_sel_fresh_enter = 0;
}

static struct fs_entry_info g_fm_tmp[128];

static void fm_load_items(struct fm_win *w) {
    if (w->search_mode) {
        fm_run_search(w, w->search_query);
        return;
    }
    int n = fs_read_dir(w->path, g_fm_tmp, 128);
    mui_list_clear(&w->list);
    for (int i = 0; i < n; i++) {
        int fallback = g_fm_tmp[i].is_dir ? MUI_LIST_ICON_DIR :
                       (g_fm_tmp[i].is_exec ? MUI_LIST_ICON_EXEC : MUI_LIST_ICON_FILE);
        char path[256];
        fm_path_join(w->path, g_fm_tmp[i].name, path, sizeof(path));
        int icon = icon_for_path(path, fallback);
        mui_list_set_item(&w->list, i, g_fm_tmp[i].name, icon);
    }
    w->list.count = n;
    fm_sync_scroll(w);
}

static void fm_refresh(struct fm_win *w) {
    int top = w->list.top;
    fm_load_items(w);
    mui_list_clear_selection(&w->list);
    w->list.cursor = -1;
    w->list.hover = -1;
    w->list.top = top;
    mui_list_scroll(&w->list, 0);
    fm_sync_scroll(w);
}

static void refresh_all_file_windows(void) {
    for (int i = 0; i < (int)(sizeof(g_fm_wins) / sizeof(g_fm_wins[0])); i++) {
        struct fm_win *w = &g_fm_wins[i];
        if (!w->used) continue;
        fm_refresh(w);
        fm_redraw(w);
    }
}

static void begin_icon_edit(struct mui_dialog *dialog, const char *base,
                            char paths[][256], const int *fallbacks, int n) {
    if (!dialog || !paths || n <= 0) return;
    if (n > ICON_EDIT_MAX) n = ICON_EDIT_MAX;
    g_icon_edit_count = n;
    for (int i = 0; i < n; i++) {
        strncpy(g_icon_edit_targets[i], paths[i],
                sizeof(g_icon_edit_targets[i]) - 1);
        g_icon_edit_targets[i][sizeof(g_icon_edit_targets[i]) - 1] = '\0';
        g_icon_edit_fallbacks[i] = fallbacks ? fallbacks[i] :
                                   MUI_LIST_ICON_FILE;
    }
    strncpy(g_icon_edit_base, base ? base : g_desktop_path,
            sizeof(g_icon_edit_base) - 1);
    g_icon_edit_base[sizeof(g_icon_edit_base) - 1] = '\0';
    g_icon_edit_dialog = dialog;
    mui_dialog_open_text(dialog, "Modify icon - enter a BMP path", "");
}

static int finish_icon_edit(struct mui_dialog *dialog) {
    if (!dialog || dialog != g_icon_edit_dialog) return 0;
    if (dialog->result < 0) {
        g_icon_edit_dialog = NULL;
        g_icon_edit_count = 0;
        return 0;
    }
    if (dialog->result <= 0) {
        if (!dialog->active) {
            g_icon_edit_dialog = NULL;
            g_icon_edit_count = 0;
        }
        return 0;
    }

    char input[MUI_TEXTBOX_MAX_LEN + 1];
    strncpy(input, mui_textbox_get_text(&dialog->input), sizeof(input) - 1);
    input[sizeof(input) - 1] = '\0';
    char source[256];
    if (strchr(input, ':')) {
        if (strlen(input) >= sizeof(source)) goto invalid_path;
        strcpy(source, input);
    } else if (input[0] == '\\' || input[0] == '/') {
        if (snprintf(source, sizeof(source), "SYS:%s", input) >=
            (int)sizeof(source))
            goto invalid_path;
    } else {
        int base_len = (int)strlen(g_icon_edit_base);
        int input_len = (int)strlen(input);
        if (base_len + input_len + 2 >= (int)sizeof(source))
            goto invalid_path;
        fm_path_join(g_icon_edit_base, input, source, sizeof(source));
    }
    for (char *p = source; *p; p++)
        if (*p == '/') *p = '\\';
    if (!name_has_ext_ci(source, ".bmp")) goto invalid_path;

    struct mui_bitmap test = {0};
    if (!mui_bmp_load_icon(&test, source)) goto invalid_path;
    int valid_size = test.w <= 256 && test.h <= 256;
    mui_bmp_free(&test);
    if (!valid_size) goto invalid_path;

    int updated = 0;
    int failed = 0;
    for (int i = 0; i < g_icon_edit_count; i++) {
        if (icon_set_path(g_icon_edit_targets[i], source,
                          g_icon_edit_fallbacks[i]) < 0) {
            failed++;
            continue;
        }
        updated++;

        if (g_icon_edit_fallbacks[i] == MUI_LIST_ICON_EXEC) {
            char app_path[256];
            fm_path_join("SYS:\\", fm_path_base(g_icon_edit_targets[i]),
                         app_path, sizeof(app_path));
            if (strcmp(app_path, g_icon_edit_targets[i]) != 0 &&
                icon_set_path(app_path, source, MUI_LIST_ICON_EXEC) < 0)
                failed++;
        }
    }

    if (failed || updated != g_icon_edit_count) {
        char message[64];
        snprintf(message, sizeof(message), "Updated %d; %d failed",
                 updated, failed + g_icon_edit_count - updated);
        mui_dialog_open_text(dialog, "Icon update incomplete", input);
        strncpy(dialog->error, message, sizeof(dialog->error) - 1);
        dialog->error[sizeof(dialog->error) - 1] = '\0';
        desktop_refresh_icons();
        refresh_all_file_windows();
        draw_panel();
        return -1;
    }

    g_icon_edit_dialog = NULL;
    g_icon_edit_count = 0;
    desktop_refresh_icons();
    refresh_all_file_windows();
    draw_panel();
    return 1;

invalid_path:
    mui_dialog_open_text(dialog, "Modify icon - enter a BMP path", input);
    strcpy(dialog->error, "Invalid or unreadable BMP file");
    return -1;
}

static void fm_select_name(struct fm_win *w, const char *name) {
    w->list.cursor = -1;
    mui_list_clear_selection(&w->list);
    for (int i = 0; i < w->list.count; i++) {
        if (strcmp(w->list.items[i].text, name) == 0) {
            mui_list_select_only(&w->list, i);
            fm_sync_scroll_value(w);
            return;
        }
    }
}

static void fm_navigate(struct fm_win *w, const char *path) {
    strncpy(w->path, path, sizeof(w->path) - 1);
    w->path[sizeof(w->path) - 1] = '\0';
    w->last_click_idx = -1;
    w->status[0] = '\0';
    w->menu_open = 0;
    w->esc_state = 0;
    w->drag_candidate = 0;
    w->search_mode = 0;
    w->search_count = 0;
    w->search_query[0] = '\0';
    fm_input_reset(w);
    fm_load_items(w);
    mui_list_clear_selection(&w->list);
    w->list.cursor = -1;
    w->list.top = 0;
    w->list.hover = -1;
    fm_sync_scroll(w);
    if (!w->hist_replay) fm_hist_push(w, w->path);
    fm_redraw(w);
}

static void fm_go_parent(struct fm_win *w) {
    char parent[128];
    fm_path_parent(w->path, parent, sizeof(parent));
    if (strcmp(parent, w->path) == 0) return;
    fm_navigate(w, parent);
}

static void fm_hist_push(struct fm_win *w, const char *path) {
    if (!path || !path[0]) return;
    if (w->hist_n > 0 && w->hist_i >= 0 && w->hist_i < w->hist_n &&
        strcmp(w->hist[w->hist_i], path) == 0)
        return;

    /* 有"前进"历史时被新导航截断 */
    int keep = (w->hist_n == 0) ? 0 : (w->hist_i + 1);
    if (keep < 0) keep = 0;
    if (keep >= FM_HIST_MAX) keep = FM_HIST_MAX - 1;
    w->hist_n = keep;
    w->hist_i = keep;

    if (w->hist_n >= FM_HIST_MAX) {
        for (int i = 1; i < FM_HIST_MAX; i++)
            memcpy(w->hist[i - 1], w->hist[i], sizeof(w->hist[0]));
        w->hist_n = FM_HIST_MAX - 1;
        w->hist_i = w->hist_n;
    }
    strncpy(w->hist[w->hist_n], path, sizeof(w->hist[0]) - 1);
    w->hist[w->hist_n][sizeof(w->hist[0]) - 1] = '\0';
    w->hist_n++;
    w->hist_i = w->hist_n - 1;
}

static void fm_hist_go(struct fm_win *w, int step) {
    int target = w->hist_i + step;
    if (target < 0 || target >= w->hist_n) return;
    char path[128];
    strncpy(path, w->hist[target], sizeof(path) - 1);
    path[sizeof(path) - 1] = '\0';
    w->hist_i = target;
    w->hist_replay = 1;
    fm_navigate(w, path);
    w->hist_replay = 0;
}

/* ---------- 搜索 ---------- */

static int fm_search_wild(const char *pat, const char *s) {
    while (*pat) {
        if (*pat == '*') {
            while (*pat == '*') pat++;
            if (!*pat) return 1;
            for (;;) {
                if (fm_search_wild(pat, s)) return 1;
                if (!*s) return 0;
                s++;
            }
        }
        if (!*s) return 0;
        char pc = *pat, sc = *s;
        if (pc >= 'A' && pc <= 'Z') pc = (char)(pc + 32);
        if (sc >= 'A' && sc <= 'Z') sc = (char)(sc + 32);
        if (pc != '?' && pc != sc) return 0;
        pat++; s++;
    }
    return *s == '\0';
}

/* 名字里含 query（不区分大小写）就算命中。 */
static int fm_search_match(const char *name, const char *query) {
    if (!query || !query[0]) return 1;
    if (strchr(query, '*') || strchr(query, '?'))
        return fm_search_wild(query, name);

    int n = (int)strlen(query);
    for (const char *p = name; *p; p++) {
        int i = 0;
        while (i < n && p[i]) {
            char a = p[i], b = query[i];
            if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if (a != b) break;
            i++;
        }
        if (i == n) return 1;
    }
    return 0;
}

static void fm_search_walk(struct fm_win *w, const char *dir,
                           const char *query, int depth) {
    if (depth > 8 || w->search_count >= FM_SEARCH_MAX) return;

    int fd = fs_opendir(dir);
    if (fd < 0) return;

    struct dirent ent;
    int rc;
    while ((rc = fs_readdir(fd, &ent)) == 1) {
        if (!ent.name[0]) continue;
        if (strcmp(ent.name, ".") == 0 || strcmp(ent.name, "..") == 0) continue;
        if (ent.attributes & 0x02) continue;          /* 跳过隐藏项 */
        if (w->search_count >= FM_SEARCH_MAX) break;
        if (fm_search_match(ent.name, query)) {
            int idx = w->search_count++;
            fm_path_join(dir, ent.name, w->search_paths[idx],
                         sizeof(w->search_paths[idx]));
            w->search_is_dir[idx] = (ent.attributes & 0x10) != 0;
        }
    }
    fs_closedir(fd);

    /* 第二遍：递归进子目录 */
    fd = fs_opendir(dir);
    if (fd < 0) return;
    while ((rc = fs_readdir(fd, &ent)) == 1) {
        if (!(ent.attributes & 0x10)) continue;
        if (strcmp(ent.name, ".") == 0 || strcmp(ent.name, "..") == 0) continue;
        if (ent.attributes & 0x02) continue;
        if (w->search_count >= FM_SEARCH_MAX) break;
        char sub[256];
        fm_path_join(dir, ent.name, sub, sizeof(sub));
        fm_search_walk(w, sub, query, depth + 1);
    }
    fs_closedir(fd);
}

/* 用当前窗口目录作为根做递归搜索，结果填进列表。 */
static void fm_run_search(struct fm_win *w, const char *query) {
    strncpy(w->search_query, query ? query : "", sizeof(w->search_query) - 1);
    w->search_query[sizeof(w->search_query) - 1] = '\0';
    w->search_count = 0;
    mui_list_clear(&w->list);

    if (w->search_query[0]) {
        fm_search_walk(w, w->path, w->search_query, 0);
        for (int i = 0; i < w->search_count; i++) {
            const char *name = fm_path_base(w->search_paths[i]);
            int fallback = w->search_is_dir[i] ? MUI_LIST_ICON_DIR :
                           (check_elf_magic(w->search_paths[i])
                                ? MUI_LIST_ICON_EXEC : MUI_LIST_ICON_FILE);
            mui_list_set_item(&w->list, i, name,
                              icon_for_path(w->search_paths[i], fallback));
        }
    }
    w->list.count = w->search_count;
    w->list.cursor = -1;
    w->list.top = 0;
    w->list.hover = -1;
    mui_list_clear_selection(&w->list);
    fm_sync_scroll(w);
}

static void fm_input_begin(struct fm_win *w, int mode, const char *prompt) {
    w->input_mode   = mode;
    strncpy(w->input_prompt, prompt, sizeof(w->input_prompt) - 1);
    w->input_prompt[sizeof(w->input_prompt) - 1] = '\0';
    mui_textbox_set_text(&w->input_box, "");
    w->input_box.base.focused = 1;
    w->input_box.base.dirty = 1;
    w->menu_open = 0;
    w->status[0] = '\0';
    w->path_fresh = 0;
    w->sel_active = 0;
    w->mouse_sel_dragging = 0;
    w->mouse_sel_fresh_enter = 0;
}

static void fm_set_status(struct fm_win *w, const char *msg) {
    strncpy(w->status, msg, sizeof(w->status) - 1);
    w->status[sizeof(w->status) - 1] = '\0';
}

static void fm_input_commit(struct fm_win *w) {
    char text[MUI_TEXTBOX_MAX_LEN + 1];
    int mode = w->input_mode;

    strncpy(text, mui_textbox_get_text(&w->input_box), sizeof(text) - 1);
    text[sizeof(text) - 1] = '\0';

    int start = 0;
    while (text[start] == ' ') start++;
    int end = (int)strlen(text);
    while (end > start && text[end - 1] == ' ') end--;
    char name[128];
    int n = end - start;
    if (n < 0) n = 0;
    if (n > (int)sizeof(name) - 1) n = sizeof(name) - 1;
    memcpy(name, text + start, n);
    name[n] = '\0';

    fm_input_reset(w);

    if (mode == FM_INPUT_NONE || (name[0] == '\0' && mode != FM_INPUT_SEARCH)) {
        fm_redraw_topbar(w);
        return;
    }

    if (mode == FM_INPUT_SEARCH) {
        w->search_mode = (name[0] != '\0');
        fm_run_search(w, name);
        fm_redraw(w);
        return;
    }

    if (mode == FM_INPUT_PATH) {
        if (strcmp(name, "..") == 0) { fm_go_parent(w); return; }
        if (strcmp(name, ".") == 0)  { fm_redraw(w); return; }

        for (char *p = name; *p; p++) {
            if (*p == '/') *p = '\\';
        }
        char path[256];
        if (strchr(name, ':'))
            snprintf(path, sizeof(path), "%s", name);
        else if (name[0] == '\\')
            snprintf(path, sizeof(path), "SYS:%s", name);
        else
            fm_path_join(w->path, name, path, sizeof(path));

        int d = fs_opendir(path);
        if (d >= 0) {
            fs_closedir(d);
            fm_navigate(w, path);
        } else {
            fm_set_status(w, "No such directory");
            fm_redraw_topbar(w);
        }
    } else if (mode == FM_INPUT_NEWDIR) {
        char p[256];
        fm_path_join(w->path, name, p, sizeof(p));
        if (fm_path_exists(p)) {
            fm_set_status(w, "Already exists");
        } else if (fs_mkdir(p) < 0) {
            fm_set_status(w, "mkdir failed");
        } else {
            fm_refresh(w);
            fm_select_name(w, name);
            desktop_refresh_icons();
            fm_set_status(w, "Created");
        }
        fm_redraw(w);
    } else if (mode == FM_INPUT_NEWFILE) {
        char fname[96];
        strncpy(fname, name, sizeof(fname) - 1);
        fname[sizeof(fname) - 1] = '\0';
        if (!is_c_source(fname)) {
            int len = strlen(fname);
            if (len < (int)sizeof(fname) - 3) {
                fname[len]     = '.';
                fname[len + 1] = 'c';
                fname[len + 2] = '\0';
            }
        }
        char p[256];
        fm_path_join(w->path, fname, p, sizeof(p));
        if (fm_path_exists(p)) {
            fm_set_status(w, "Already exists");
        } else {
            int fd = fs_open(p, FS_O_WRONLY | FS_O_CREAT | FS_O_TRUNC);
            if (fd < 0) {
                fm_set_status(w, "Create failed");
            } else {
                fs_close(fd);
                fm_refresh(w);
                fm_select_name(w, fname);
                desktop_refresh_icons();
                fm_set_status(w, "Created");
            }
        }
        fm_redraw(w);
    }
}

static void fm_open_selected(struct fm_win *w, int new_window) {
    int idx = w->list.cursor;
    if (idx < 0 || idx >= w->list.count) {
        if (mui_list_selected_count(&w->list) == 1) {
            for (int i = 0; i < w->list.count; i++)
                if (w->list.selected[i]) { idx = i; break; }
        }
    }
    if (idx < 0 || idx >= w->list.count) return;

    char path[256];
    fm_item_path(w, idx, path, sizeof(path));
    int icon = icon_effective_type(w->list.items[idx].icon);

    if (icon == MUI_LIST_ICON_DIR) {
        if (new_window) open_folder_window(path);
        else            fm_navigate(w, path);
    } else if (is_c_source(w->list.items[idx].text)) {
        open_source_file(path);
    } else if (is_image_file(w->list.items[idx].text)) {
        open_photo_file(path);
    } else if (desktop_is_archive_file(w->list.items[idx].text)) {
        open_archive_tool(path);
    } else if (icon == MUI_LIST_ICON_EXEC) {
        exec_elf(path);
    } else {
        fm_set_status(w, "Can't open this file");
        fm_redraw(w);
    }
}

static void fm_delete_selected(struct fm_win *w) {
    char paths[CLIP_MAX][256];
    int n = fm_collect_selection(w, paths, CLIP_MAX);
    if (n == 0) return;

    int ok = 0;
    for (int i = 0; i < n; i++) {
        if (fm_remove_recursive(paths[i]) >= 0) {
            icon_catalog_forget_path(paths[i]);
            ok++;
        }
    }

    fm_refresh(w);
    desktop_refresh_icons();
    fm_set_status(w, ok > 0 ? "Deleted" : "Delete failed");
    fm_redraw(w);
}

static void fm_paste(struct fm_win *w) {
    if (g_clip_count <= 0) {
        fm_set_status(w, "Clipboard empty");
        fm_redraw(w);
        return;
    }

    int done = 0;
    int cut = g_clip_cut;

    for (int i = 0; i < g_clip_count; i++) {
        const char *src = g_clip_paths[i];
        const char *base = fm_path_base(src);
        if (!base[0]) continue;
        if (fm_path_is_inside(w->path, src)) continue;

        char src_dir[256];
        fm_path_parent(src, src_dir, sizeof(src_dir));
        if (cut && strcmp(src_dir, w->path) == 0) continue;

        char dst[256];
        fm_unique_path(w->path, base, dst, sizeof(dst));

        int r = cut ? fm_rename_path(src, dst) : fm_copy_recursive(src, dst);
        if (r >= 0) done++;
    }

    if (cut && done > 0) g_clip_count = 0;
    fm_refresh(w);
    desktop_refresh_icons();
    fm_set_status(w, done > 0 ? (cut ? "Moved" : "Pasted") : "Paste failed");
    fm_redraw(w);
}

/* 命令栏按钮动作。 */
static void fm_cmd_click(struct fm_win *w, int idx) {
    if (!fm_cmd_enabled(w, idx)) return;
    if (w->input_mode != FM_INPUT_NONE) fm_input_reset(w);

    switch (idx) {
        case FM_CMD_NEW:
            fm_input_begin(w, FM_INPUT_NEWDIR, "New folder: ");
            fm_redraw(w);
            break;
        case FM_CMD_COPY:
        case FM_CMD_CUT: {
            int n = fm_collect_selection(w, g_clip_paths, CLIP_MAX);
            if (n > 0) {
                g_clip_count = n;
                g_clip_cut = (idx == FM_CMD_CUT);
                fm_set_status(w, (idx == FM_CMD_CUT) ? "Cut" : "Copied");
            } else {
                fm_set_status(w, "Nothing selected");
            }
            fm_redraw(w);
            break;
        }
        case FM_CMD_PASTE:
            fm_paste(w);
            break;
        case FM_CMD_RENAME: {
            int sel = w->list.cursor;
            if (sel < 0 || sel >= w->list.count || !w->list.selected[sel]) {
                sel = -1;
                for (int i = 0; i < w->list.count; i++)
                    if (w->list.selected[i]) { sel = i; break; }
            }
            if (sel >= 0 && sel < w->list.count) {
                char full[256], dir[256];
                fm_item_path(w, sel, full, sizeof(full));
                fm_path_parent(full, dir, sizeof(dir));
                mui_dialog_open_rename(&w->dialog, dir, w->list.items[sel].text);
                fm_redraw(w);
            }
            break;
        }
        case FM_CMD_DELETE:
            fm_delete_selected(w);
            break;
        case FM_CMD_SHARE:
            fm_set_status(w, "Sharing is not available yet");
            fm_redraw(w);
            break;
        default:
            break;
    }
}

#define DRAG_MAX 32
static char g_drag_paths[DRAG_MAX][256];static int  g_drag_count = 0;
static int  g_drag_active = 0;
static int  g_drag_armed = 0;
static int  g_drag_src_fm = -1;

static void drag_clear(void) {
    g_drag_active = 0;
    g_drag_armed = 0;
    g_drag_count = 0;
    g_drag_src_fm = -1;
}

static void fm_drag_begin(struct fm_win *w) {
    int n = fm_collect_selection(w, g_drag_paths, DRAG_MAX);
    if (n <= 0) return;
    g_drag_count = n;
    g_drag_active = 1;
    g_drag_armed = 0;
    g_drag_src_fm = (int)(w - g_fm_wins);
}

static int fm_move_into(const char *src, const char *dest_dir) {
    if (strcmp(src, dest_dir) == 0) return -1;
    if (fm_path_is_inside(dest_dir, src)) return -1;

    char src_dir[256];
    fm_path_parent(src, src_dir, sizeof(src_dir));
    if (strcmp(src_dir, dest_dir) == 0) return -1;

    const char *base = fm_path_base(src);
    char dst[256];
    fm_unique_path(dest_dir, base, dst, sizeof(dst));
    return fm_rename_path(src, dst);
}

static void fm_drop_to_dir(struct fm_win *w, const char *dest_dir) {
    if (!g_drag_active) return;
    if (!g_drag_armed) {
        drag_clear();
        return;
    }

    int moved = 0;
    int tried = 0;
    for (int i = 0; i < g_drag_count; i++) {
        char src_dir[256];
        fm_path_parent(g_drag_paths[i], src_dir, sizeof(src_dir));
        if (strcmp(src_dir, dest_dir) == 0) continue;
        tried++;
        if (fm_move_into(g_drag_paths[i], dest_dir) >= 0) moved++;
    }

    int src_idx = g_drag_src_fm;
    drag_clear();

    if (src_idx >= 0 && src_idx < MAX_FM_WINDOWS && g_fm_wins[src_idx].used) {
        fm_refresh(&g_fm_wins[src_idx]);
        if (&g_fm_wins[src_idx] != w)
            fm_redraw(&g_fm_wins[src_idx]);
    }

    if (w) {
        fm_refresh(w);
        if (moved > 0)      fm_set_status(w, "Moved");
        else if (tried > 0) fm_set_status(w, "Move failed");
        fm_redraw(w);
    }

    desktop_refresh_icons();
}

static void fm_finish_drag(struct fm_win *w, int mx, int my) {
    if (!g_drag_active || g_drag_src_fm != (int)(w - g_fm_wins)) return;
    if (mx < 0 || my < 0 || mx >= w->cw || my >= w->ch) return;

    int row = mui_list_hit(&w->list, mx, my - FM_TOP_BAR_H);
    char dest[256];
    if (row >= 0 && w->list.items[row].icon == MUI_LIST_ICON_DIR)
        fm_path_join(w->path, w->list.items[row].text, dest, sizeof(dest));
    else
        snprintf(dest, sizeof(dest), "%s", w->path);

    if (strcmp(dest, w->path) == 0) {
        drag_clear();
        fm_redraw(w);
        return;
    }
    fm_drop_to_dir(w, dest);
}

static int compile_source_path(const char *src) {
    if (!src || !is_c_source(src)) return 0;
    char parent[256], stem[128], out[256];
    strncpy(stem, fm_path_base(src), sizeof(stem) - 1);
    stem[sizeof(stem) - 1] = '\0';
    int len = (int)strlen(stem);
    if (len > 2 && stem[len - 2] == '.' &&
        (stem[len - 1] == 'c' || stem[len - 1] == 'C'))
        stem[len - 2] = '\0';
    fm_path_parent(src, parent, sizeof(parent));
    fm_path_join(parent, stem, out, sizeof(out));

    char *argv[] = { "TCC", "-xc", "-o", out, (char*)src, NULL };
    struct spawn_params sp = {
        .size = sizeof(sp),
        .in_fd = SPAWN_FD_NULL, .out_fd = SPAWN_FD_NULL, .err_fd = SPAWN_FD_NULL,
        .in_pipe = -1, .out_pipe = -1, .err_pipe = -1,
        .in_pty = -1, .out_pty = -1, .err_pty = -1,
        .flags = 0, .envp = 0, .out_pid = 0,
        .child_class = CLASS_USER, .child_caps = 0,
    };
    int h = proc_spawn("SYS:/SYSTEM/DEV/TCC", argv, &sp);
    if (h < 0) return 0;
    int st = 0, wr = proc_wait(h, &st, 0);
    proc_close(h);
    return wr == 0 && st == 0;
}

static void fm_compile_selected(struct fm_win *w, int idx) {
    if (!w || idx < 0 || idx >= w->list.count) return;
    char src[256];
    fm_item_path(w, idx, src, sizeof(src));
    int ok = compile_source_path(src);
    fm_refresh(w);
    desktop_refresh_icons();
    fm_set_status(w, ok ? "Compiled" : "Compile failed");
    fm_redraw(w);
}

static void desk_compile_file(int idx) {
    if (idx < 0 || idx >= g_file_count || g_files[idx].is_dir) return;
    char src[256];
    fm_path_join(g_desktop_path, g_files[idx].name, src, sizeof(src));
    if (compile_source_path(src)) desktop_refresh_icons();
}

static void fm_start_icon_edit(struct fm_win *w, int target) {
    int n = fm_collect_selection(w, g_icon_edit_targets, ICON_EDIT_MAX);
    int out = 0;
    for (int i = 0; i < w->list.count && out < n; i++) {
        if (!w->list.selected[i]) continue;
        g_icon_edit_fallbacks[out++] =
            icon_effective_type(w->list.items[i].icon);
    }
    if (out == 0 && n > 0)
        g_icon_edit_fallbacks[0] =
            icon_effective_type(w->list.items[target].icon);
    begin_icon_edit(&w->dialog, w->path, g_icon_edit_targets,
                    g_icon_edit_fallbacks, n);
    fm_redraw(w);
}

static void fm_menu_action(struct fm_win *w, int item) {
    int target = w->menu_target;

    if (target >= 0 && target < w->list.count) {
        int selected_count = mui_list_selected_count(&w->list);
        int is_file = w->list.items[target].icon == MUI_LIST_ICON_FILE;
        int is_source = is_file && is_c_source(w->list.items[target].text);
        int icon_item = selected_count > 1 ? 3 :
                        (is_source ? 6 : (is_file ? 5 : 4));
        if (item == 0 || item == 1) {
            int n = fm_collect_selection(w, g_clip_paths, CLIP_MAX);
            if (n > 0) {
                g_clip_count = n;
                g_clip_cut = (item == 1);
                fm_set_status(w, (item == 1) ? "Cut" : "Copied");
            }
            fm_redraw(w);
        } else if (item == 2) {
            fm_delete_selected(w);
        } else if (item == 3 && selected_count > 1) {
            fm_start_icon_edit(w, target);
        } else if (item == 3) {
            if (selected_count <= 1) {
                int idx = w->list.cursor;
                if (idx < 0 || idx >= w->list.count || !w->list.selected[idx])
                    idx = target;
                if (idx >= 0 && idx < w->list.count) {
                    mui_dialog_open_rename(&w->dialog, w->path,
                                           w->list.items[idx].text);
                    fm_redraw(w);
                }
            }
        } else if (item == icon_item) {
            fm_start_icon_edit(w, target);
        } else if (item == 4) {
            if (is_file) {
                char path[256];
                fm_item_path(w, target, path, sizeof(path));
                if (open_archive_tool(path) < 0) {
                    fm_set_status(w, "Could not start 7-Zip");
                    fm_redraw(w);
                }
            }
        } else if (item == 5) {
            if (is_source) fm_compile_selected(w, target);
        }
        return;
    }

    if (item == 0) {
        fm_refresh(w);
        fm_redraw(w);
    } else if (item == 1) {
        fm_paste(w);
    } else if (item == 2) {
        fm_input_begin(w, FM_INPUT_NEWDIR, "New Dir: ");
        fm_redraw(w);
    } else if (item == 3) {
        fm_input_begin(w, FM_INPUT_NEWFILE, "New C: ");
        fm_redraw(w);
    }
}

static void fm_move_cursor(struct fm_win *w, int delta, int extend) {
    if (w->list.count <= 0) return;
    int cur = w->list.cursor;
    if (cur < 0) cur = (delta > 0) ? -1 : w->list.count;
    cur += delta;
    if (cur < 0) cur = 0;
    if (cur >= w->list.count) cur = w->list.count - 1;

    if (extend) {
        w->list.cursor = cur;
        w->list.selected[cur] = 1;
        mui_list_ensure_visible(&w->list, cur);
    } else {
        mui_list_select_only(&w->list, cur);
    }
    fm_sync_scroll_value(w);
    fm_redraw(w);
}

static void fm_handle_esc_seq(struct fm_win *w, const char *seq, unsigned int mods) {
    if (strcmp(seq, "[A") == 0) {
        /* 上方向键 */
        if (w->input_mode != FM_INPUT_NONE) {
            if (w->path_fresh || (w->sel_active && w->sel_start != w->sel_end)) {
                w->path_fresh = 0;
                w->sel_active = 0;
                mui_textbox_cursor_home(&w->input_box);
            } else {
                mui_textbox_move_cursor(&w->input_box, -1);
            }
            fm_redraw_topbar(w);
        } else {
            fm_move_cursor(w, -1, (mods & WM_MOD_SHIFT) != 0);
        }
    } else if (strcmp(seq, "[B") == 0) {
        /* 下方向键 */
        if (w->input_mode != FM_INPUT_NONE) {
            if (w->path_fresh || (w->sel_active && w->sel_start != w->sel_end)) {
                w->path_fresh = 0;
                w->sel_active = 0;
                mui_textbox_cursor_end(&w->input_box);
            } else {
                mui_textbox_move_cursor(&w->input_box, 1);
            }
            fm_redraw_topbar(w);
        } else {
            fm_move_cursor(w, 1, (mods & WM_MOD_SHIFT) != 0);
        }
    } else if (strcmp(seq, "[5~") == 0) {
        mui_scroll_page(&w->scroll, -1);
        w->scroll_dirty = 0;
        fm_sync_scroll_value(w);
        fm_redraw(w);
    } else if (strcmp(seq, "[6~") == 0) {
        mui_scroll_page(&w->scroll, 1);
        w->scroll_dirty = 0;
        fm_sync_scroll_value(w);
        fm_redraw(w);
    } else if (strcmp(seq, "[3~") == 0) {
        if (w->input_mode != FM_INPUT_NONE) {
            if (w->path_fresh || (w->sel_active && w->sel_start != w->sel_end)) {
                mui_textbox_set_text(&w->input_box, "");
                w->path_fresh = 0;
                w->sel_active = 0;
                fm_redraw_topbar(w);
            }
        } else {
            if (!w->esc_was_ui) fm_delete_selected(w);
        }
    } else if (strcmp(seq, "[C") == 0) {
        /* 右方向键 */
        if (w->input_mode != FM_INPUT_NONE) {
            if (w->path_fresh || (w->sel_active && w->sel_start != w->sel_end)) {
                w->path_fresh = 0;
                w->sel_active = 0;
                mui_textbox_cursor_end(&w->input_box);
            } else {
                mui_textbox_move_cursor(&w->input_box, 1);
            }
            fm_redraw_topbar(w);
        }
    } else if (strcmp(seq, "[D") == 0) {
        /* 左方向键 */
        if (w->input_mode != FM_INPUT_NONE) {
            if (w->path_fresh || (w->sel_active && w->sel_start != w->sel_end)) {
                w->path_fresh = 0;
                w->sel_active = 0;
                mui_textbox_cursor_home(&w->input_box);
            } else {
                mui_textbox_move_cursor(&w->input_box, -1);
            }
            fm_redraw_topbar(w);
        }
    } else if (strcmp(seq, "[H") == 0) {
        if (w->input_mode != FM_INPUT_NONE) {
            w->path_fresh = 0;
            w->sel_active = 0;
            mui_textbox_cursor_home(&w->input_box);
            fm_redraw_topbar(w);
        } else {
            if (w->list.count > 0) mui_list_select_only(&w->list, 0);
            fm_sync_scroll_value(w);
            fm_redraw(w);
        }
    } else if (strcmp(seq, "[F") == 0) {
        if (w->input_mode != FM_INPUT_NONE) {
            w->path_fresh = 0;
            w->sel_active = 0;
            mui_textbox_cursor_end(&w->input_box);
            fm_redraw_topbar(w);
        } else {
            if (w->list.count > 0) mui_list_select_only(&w->list, w->list.count - 1);
            fm_sync_scroll_value(w);
            fm_redraw(w);
        }
    }
}

static void fm_handle_key(struct fm_win *w, int key, unsigned int mods) {
    struct mui_textbox *target = NULL;
    if (w->dialog.active) 
        target = &w->dialog.input;
    else if (w->input_mode != FM_INPUT_NONE) 
        target = &w->input_box;

    if (target) {
        if (ime_process_key(&w->ime, key, mods, target, NULL, NULL)) {
            const char *hint = ime_get_hint(&w->ime);
            if (w->dialog.active) {
                strncpy(w->dialog.error, hint, sizeof(w->dialog.error) - 1);
                w->dialog.error[sizeof(w->dialog.error) - 1] = '\0';
                fm_redraw(w);
            } else {
                strncpy(w->status, hint, sizeof(w->status) - 1);
                w->status[sizeof(w->status) - 1] = '\0';
                fm_redraw_topbar(w);
            }
            return;
        }
    }

    if (w->dialog.active) {
        mui_dialog_key(&w->dialog, key, g_tick);
        if (!w->dialog.active) {
            if (g_icon_edit_dialog == &w->dialog) {
                if (finish_icon_edit(&w->dialog) > 0)
                    fm_set_status(w, "Icon updated");
            } else if (w->dialog.result > 0) {
                desktop_sync_dialog_rename(&w->dialog);
                fm_refresh(w);
                fm_set_status(w, "Renamed");
                desktop_refresh_icons();
            }
            fm_redraw(w);
        } else {
            fm_redraw(w);
        }
        return;
    }

    if (key == 8 && (mods & WM_MOD_CTRL)) {
        toggle_safeguard();
        return;
    }

    if (w->esc_state) {
        if (w->esc_state == 1) {
            if (key == '[') {
                w->esc_state = 2;
                w->esc_len = 1;
                w->esc_buf[0] = '[';
                w->esc_buf[1] = '\0';
                return;
            }
            w->esc_state = 0;
        } else {
            if (w->esc_len < (int)sizeof(w->esc_buf) - 1) {
                w->esc_buf[w->esc_len++] = (char)key;
                w->esc_buf[w->esc_len] = '\0';
            }
            if (key == '~' || (key >= 'A' && key <= 'Z')) {
                w->esc_state = 0;
                /* 注意：不在这里清零 path_fresh，交给 fm_handle_esc_seq 判断 */
                fm_handle_esc_seq(w, w->esc_buf, mods);
                return;
            }
            return;
        }
    }

    if (key == 27) {
        w->esc_state = 1;
        w->esc_len = 0;
        w->esc_buf[0] = '\0';
        w->esc_was_ui = (w->input_mode != FM_INPUT_NONE || w->menu_open);
        w->path_fresh = 0;
        w->sel_active = 0;
        if (w->input_mode != FM_INPUT_NONE) {
            int was_search = (w->input_mode == FM_INPUT_SEARCH);
            fm_input_reset(w);
            if (was_search && w->search_mode) {
                w->search_mode = 0;
                w->search_query[0] = '\0';
                fm_refresh(w);
            }
        } else if (w->menu_open) {
            w->menu_open = 0;
        } else if (w->search_mode) {
            w->search_mode = 0;
            w->search_query[0] = '\0';
            fm_refresh(w);
        }
        fm_redraw(w);
        return;
    }

    w->status[0] = '\0';

    if (key == '\r' || key == '\n') {
        if (w->menu_open) { w->menu_open = 0; fm_redraw(w); return; }
        if (w->input_mode != FM_INPUT_NONE) fm_input_commit(w);
        else fm_open_selected(w, (mods & WM_MOD_CTRL) != 0);
        return;
    }

    if (key == '\b' || key == 127) {
        if (w->path_fresh) {
            mui_textbox_set_text(&w->input_box, "");
            w->path_fresh = 0;
            w->sel_active = 0;
            fm_redraw_topbar(w);
            return;
        }
        if (w->sel_active && w->sel_start != w->sel_end) {
            mui_textbox_set_text(&w->input_box, "");
            w->sel_active = 0;
            fm_redraw_topbar(w);
            return;
        }
        if (w->input_mode != FM_INPUT_NONE &&
            mui_textbox_get_text(&w->input_box)[0] != '\0') {
            if (w->input_box.base.on_key)
                w->input_box.base.on_key(&w->input_box.base, key);
            fm_redraw_topbar(w);
            return;
        }
        fm_input_reset(w);
        fm_go_parent(w);
        return;
    }

    if (key >= 32 && key < 127) {
        int was_input = (w->input_mode != FM_INPUT_NONE);
        if (!was_input) {
            w->menu_open = 0;
            mui_list_clear_selection(&w->list);
            w->list.cursor = -1;
            fm_input_begin(w, FM_INPUT_PATH, "");
        } else if (w->path_fresh) {
            mui_textbox_set_text(&w->input_box, "");
            w->path_fresh = 0;
            w->sel_active = 0;
        } else if (w->sel_active && w->sel_start != w->sel_end) {
            /* 有选区时输入，清空整段（简化处理） */
            mui_textbox_set_text(&w->input_box, "");
            w->sel_active = 0;
        }
        if (w->input_box.base.on_key)
            w->input_box.base.on_key(&w->input_box.base, key);

        if (was_input) fm_redraw_topbar(w);
        else           fm_redraw(w);
    }
}

static struct fm_win *open_folder_window(const char *path) {
    struct fm_win *w = NULL;

    for (int i = 0; i < MAX_FM_WINDOWS; i++) {
        if (!g_fm_wins[i].used) { w = &g_fm_wins[i]; break; }
    }
    if (!w) w = &g_fm_wins[0];

    if (!w->used) {
        memset(w, 0, sizeof(*w));
        w->cw = 720; w->ch = 460;
        w->last_click_idx = -1;
        w->menu_target = -1;
        snprintf(w->shm_name, sizeof(w->shm_name), "fm-%d-%d",
                 (int)(w - g_fm_wins), ++g_fm_shm_gen);
        char ev_name[24];
        snprintf(ev_name, sizeof(ev_name), "fm-ev-%d", (int)(w - g_fm_wins));

        char title[32];
        const char *base = fm_path_base(path);
        if (base && base[0]) snprintf(title, sizeof(title), "Files - %s", base);
        else                 snprintf(title, sizeof(title), "Files");

        if (wm_create_window(title, WM_KIND_NORMAL, 0, 0, w->cw, w->ch,
                             &w->pixels, &w->hdr, w->shm_name, ev_name, &w->ev) < 0) {
            return NULL;
        }
        w->used = 1;
        w->map_size = shm_total_size(w->cw, w->ch);

        mui_list_init(&w->list, FM_SIDEBAR_W, FM_TOP_BAR_H,
                      w->cw - FM_SIDEBAR_W - FM_SCROLL_W,
                      w->ch - FM_TOP_BAR_H, FM_ROW_H);
        w->list.scrollbar_w = 0;
        w->list.paint_icon = fm_paint_icon;
        w->list.bg = FM_COL_BG;
        w->list.fg = FM_COL_TEXT;
        w->list.sel_bg = 0x2F4F63;
        w->list.cur_bg = FM_COL_SELECT;
        w->list.hover_bg = FM_COL_HOVER;
        w->list.bar_bg = FM_COL_BG;
        w->list.bar_fg = 0x5A5A5A;

        mui_scroll_init(&w->scroll, w->cw - FM_SCROLL_W, FM_TOP_BAR_H,
                        FM_SCROLL_W, w->ch - FM_TOP_BAR_H);
        w->scroll.base.user = w;
        w->scroll.on_change = fm_scroll_on_change;

        mui_textbox_init(&w->input_box, 0, 0, w->cw - 8);
        w->input_box.base.focused = 0;

        mui_dialog_init(&w->dialog);
        ime_init(&w->ime);
    }

    fm_navigate(w, path);
    return w;
}

static void close_fm_window(struct fm_win *w) {
    if (!w->used) return;
    struct wm_destroy_request dr;
    memset(&dr, 0, sizeof(dr));
    dr.magic = WM_MAGIC; dr.type = WM_REQ_DESTROY;
    dr.owner_pid = proc_getpid();
    strncpy(dr.shm_name, w->shm_name, sizeof(dr.shm_name) - 1);
    pipe_write(g_inbox_w, &dr, sizeof(dr));

    sys_munmap((unsigned int)w->hdr,
           w->map_size ? w->map_size : shm_total_size(w->cw, w->ch));
    if (w->ev >= 0) pipe_close(w->ev);
    if (g_drag_src_fm == (int)(w - g_fm_wins)) drag_clear();
    w->ev = -1;
    w->hdr = NULL;
    w->pixels = NULL;
    w->used = 0;
}

static void fm_resize_window(struct fm_win *w, int new_cw, int new_ch) {
    if (new_cw <= 0 || new_ch <= 0) return;
    if (new_cw > 2048 || new_ch > 1536) return;
    if (new_cw == w->cw && new_ch == w->ch) return;

    char new_shm[16];
    snprintf(new_shm, sizeof(new_shm), "fm-%d-%d",
             (int)(w - g_fm_wins), ++g_fm_shm_gen);

    int shm_size = shm_total_size(new_cw, new_ch);
    int shm_id = sys_shm_open(new_shm, shm_size, 0);
    if (shm_id < 0) return;

    unsigned int addr = sys_mmap(0, shm_size, PROT_READ | PROT_WRITE, MAP_SHARED, shm_id, 0);
    if ((int)addr <= 0) return;

    struct shm_hdr *new_hdr = (struct shm_hdr*)addr;
    unsigned int *new_pixels = (unsigned int*)(addr + SHM_HDR_SIZE);
    for (int i = 0; i < new_cw * new_ch; i++) new_pixels[i] = 0x1A1A1E;
    new_hdr->counter = 0;
    new_hdr->cur_x0 = SHM_DIRTY_EMPTY; new_hdr->cur_y0 = 0;
    new_hdr->cur_x1 = 0; new_hdr->cur_y1 = 0;
    new_hdr->pub_x0 = SHM_DIRTY_EMPTY; new_hdr->pub_y0 = 0;
    new_hdr->pub_x1 = 0; new_hdr->pub_y1 = 0;

    struct wm_resize_request req;
    memset(&req, 0, sizeof(req));
    req.magic = WM_MAGIC;
    req.type = WM_REQ_RESIZE;
    req.owner_pid = proc_getpid();
    strncpy(req.old_shm, w->shm_name, sizeof(req.old_shm) - 1);
    strncpy(req.new_shm, new_shm, sizeof(req.new_shm) - 1);
    req.new_w = new_cw;
    req.new_h = new_ch;
    pipe_write(g_inbox_w, &req, sizeof(req));

    sys_munmap((unsigned int)w->hdr,
           w->map_size ? w->map_size : shm_total_size(w->cw, w->ch));

    w->cw = new_cw;
    w->ch = new_ch;
    w->map_size = shm_size;
    w->pixels = new_pixels;
    w->hdr = new_hdr;
    strncpy(w->shm_name, new_shm, sizeof(w->shm_name) - 1);

    w->list.base.w = new_cw - FM_SCROLL_W;
    w->list.base.h = new_ch - FM_TOP_BAR_H;
    mui_list_scroll(&w->list, 0);
    fm_sync_scroll(w);
    w->menu_open = 0;
    fm_redraw(w);
    shm_mark_rect(w->hdr, 0, 0, w->cw, w->ch);
    shm_publish(w->hdr);
}

static void handle_fm_event(struct fm_win *w, struct wm_event *ev) {
    if (ev->type == WM_EV_CLOSE_REQUEST) {
        close_fm_window(w);
        return;
    }
    if (ev->type == WM_EV_NEW_TAB) {
        open_folder_window(w->path);
        return;
    }

    if (ev->type == WM_EV_RESIZE) {
        fm_resize_window(w, (int)ev->code, (int)ev->extra);
        return;
    }

    if (ev->type == WM_EV_FOCUS_OUT) {
        if (w->dialog.active) {
            mui_dialog_close(&w->dialog);
            finish_icon_edit(&w->dialog);
            fm_redraw(w);
        }
        if (w->menu_open) {
            w->menu_open = 0;
            fm_redraw(w);
        }
        return;
    }

    if (ev->type == WM_EV_KEY) {
        fm_handle_key(w, (int)ev->code, ev->extra);
        return;
    }

    if (w->dialog.active &&
        (ev->type == WM_EV_MOUSE_DOWN || ev->type == WM_EV_MOUSE_UP ||
         ev->type == WM_EV_MOUSE_MOVE || ev->type == WM_EV_MOUSE_LEAVE ||
         ev->type == WM_EV_WHEEL || ev->type == WM_EV_DROP)) {
        return;
    }

    if (ev->type == WM_EV_WHEEL) {
        if (!w->menu_open) {
            mui_scroll_by(&w->scroll, (int)ev->code);
            w->scroll_dirty = 0;
            fm_sync_scroll_value(w);
            w->list.hover = mui_list_hit(&w->list, ev->x - FM_SIDEBAR_W, ev->y - FM_TOP_BAR_H);
            fm_redraw_scroll(w);
        }
        return;
    }

    if (ev->type == WM_EV_DROP) {
        fm_drop_to_dir(w, w->path);
        return;
    }

    if (ev->type == WM_EV_MOUSE_MOVE) {
        /* 路径栏拖动选择 */
        if (w->mouse_sel_dragging && w->input_mode == FM_INPUT_PATH) {
            int dx = ev->x - w->mouse_sel_start_x;
            if (dx < 0) dx = -dx;
            if (dx < 4) return;

            w->path_fresh = 0;
            const char *txt = mui_textbox_get_text(&w->input_box);
            int ax, ay, aw, ah;
            fm_addr_rect(w, &ax, &ay, &aw, &ah);
            int px = ax + 10 + mui_text_width(w->input_prompt);
            int idx = fm_char_index_at(px, ev->x, txt);

            w->sel_start = w->mouse_sel_anchor;
            w->sel_end = idx;
            w->sel_active = (w->sel_start != w->sel_end);
            fm_redraw_topbar(w);
            return;
        }

        if (w->menu_open) {
            int h = fm_menu_hit(w, ev->x, ev->y);
            if (h != w->menu_hover) {
                w->menu_hover = h;
                fm_redraw_menu(w);
            }
            return;
        }

        /* 顶栏按钮悬停 */
        if (ev->y < FM_TOP_BAR_H) {
            int nb = fm_nav_btn_at(ev->x, ev->y);
            int cb = fm_cmd_btn_at(w, ev->x, ev->y);
            if (nb != w->nav_btn_hover || cb != w->cmd_btn_hover) {
                w->nav_btn_hover = nb;
                w->cmd_btn_hover = cb;
                fm_redraw_topbar(w);
            }
            if (w->list.hover >= 0) {
                int hold = w->list.hover;
                w->list.hover = -1;
                fm_setup_surface(w);
                fm_paint_row(w, hold);
                fm_publish(w);
            }
            return;
        }
        if (w->nav_btn_hover >= 0 || w->cmd_btn_hover >= 0) {
            w->nav_btn_hover = -1;
            w->cmd_btn_hover = -1;
            fm_redraw_topbar(w);
        }

        int nav = fm_nav_hit(w, ev->x, ev->y);
        if (nav != w->nav_hover) {
            int old = w->nav_hover;
            w->nav_hover = nav;
            fm_setup_surface(w);
            if (old >= 0 || nav >= 0) fm_paint_sidebar(w);
            fm_publish(w);
        }
        if (ev->x < FM_SIDEBAR_W) return;

        int over_scroll = (ev->x >= w->cw - FM_SCROLL_W &&
                           ev->y >= FM_TOP_BAR_H);
        if (over_scroll || w->scroll.dragging) {
            if (over_scroll && !w->scroll.base.hover) {
                w->scroll.base.hover = 1;
                fm_setup_surface(w);
                fm_paint_scroll(w);
                fm_publish(w);
            }

            if (w->scroll.base.on_mouse_move)
                w->scroll.base.on_mouse_move(&w->scroll.base,
                                             ev->x - w->scroll.base.x,
                                             ev->y - w->scroll.base.y);

            if (w->scroll_dirty) {
                w->scroll_dirty = 0;
                fm_sync_scroll_value(w);
                fm_redraw_scroll(w);
            }

            if (w->list.hover >= 0) {
                int old = w->list.hover;
                w->list.hover = -1;
                fm_setup_surface(w);
                fm_paint_row(w, old);
                fm_publish(w);
            }
            return;
        }

        if (w->scroll.base.hover) {
            w->scroll.base.hover = 0;
            fm_setup_surface(w);
            fm_paint_scroll(w);
            fm_publish(w);
        }

        if (w->drag_candidate && (ev->code & WM_BTN_LEFT) && !w->drag_moved) {
            int dx = ev->x - w->drag_start_x;
            int dy = ev->y - w->drag_start_y;
            if (dx * dx + dy * dy >= 36) {
                w->drag_moved = 1;
                g_drag_armed = 1;
            }
        }

        int hit = mui_list_hit(&w->list, ev->x - FM_SIDEBAR_W, ev->y - FM_TOP_BAR_H);
        if (hit != w->list.hover) {
            int old = w->list.hover;
            w->list.hover = hit;
            fm_redraw_hover(w, old, hit);
        }
        return;
    }

    if (ev->type == WM_EV_MOUSE_LEAVE) {
        fm_setup_surface(w);
        if (w->nav_btn_hover >= 0 || w->cmd_btn_hover >= 0) {
            w->nav_btn_hover = -1;
            w->cmd_btn_hover = -1;
            fm_paint_topbar(w);
        }
        int old = w->list.hover;
        w->list.hover = -1;
        if (old >= 0) fm_paint_row(w, old);

        if (w->scroll.base.hover && !w->scroll.dragging) {
            w->scroll.base.hover = 0;
            fm_paint_scroll(w);
        }
        if (w->menu_open) {
            w->menu_hover = -1;
            draw_fm_menu(w);
        }
        fm_publish(w);
        return;
    }

    if (ev->type == WM_EV_MOUSE_UP && (ev->code & WM_BTN_LEFT)) {
        if (w->mouse_sel_dragging) {
            w->mouse_sel_dragging = 0;
            if (!w->sel_active) {
                if (w->mouse_sel_fresh_enter) {
                    w->path_fresh = 1;
                } else {
                    w->path_fresh = 0;
                    fm_textbox_set_cursor_byte(&w->input_box,
                                               w->mouse_sel_anchor);
                }
                fm_redraw_topbar(w);
            }
            w->mouse_sel_fresh_enter = 0;
            return;
        }

        if (w->scroll.dragging) {
            if (w->scroll.base.on_mouse_up)
                w->scroll.base.on_mouse_up(&w->scroll.base,
                                           ev->x - w->scroll.base.x,
                                           ev->y - w->scroll.base.y, 1);
            w->scroll_dirty = 0;
            fm_setup_surface(w);
            fm_paint_scroll(w);
            fm_publish(w);
            w->drag_candidate = 0;
            return;
        }

        w->drag_candidate = 0;
        if (g_drag_active && g_drag_src_fm == (int)(w - g_fm_wins)) {
            if (ev->extra & WM_MOD_DROP_OUTSIDE) {
                /* 等 WM 把 WM_EV_DROP 发给目标窗口 */
            } else if (!w->drag_moved) {
                drag_clear();
            } else if (ev->x >= 0 && ev->y >= 0 &&
                       ev->x < w->cw && ev->y < w->ch) {
                fm_finish_drag(w, ev->x, ev->y);
            } else {
                drag_clear();
            }
        }
        return;
    }

    if (ev->type != WM_EV_MOUSE_DOWN) return;

    if (g_drag_active) drag_clear();
    w->status[0] = '\0';

    unsigned int mods = ev->extra;
    int right = (ev->code & WM_BTN_RIGHT) != 0;
    int left  = (ev->code & WM_BTN_LEFT) != 0;

    /* ============================================================
     * ★ 关键修复①：任何位置的鼠标右键按下，只要处于"全选"状态，
     *   一律取消全选，保留路径编辑模式，光标回归可见。
     *   - 点在路径栏：光标定位到点击处
     *   - 点在文件列表：光标停在末尾（或保持原位）
     *   此后打字为"插入"，绝不清空整段地址。
     * ============================================================ */
    if (right && w->path_fresh && w->input_mode == FM_INPUT_PATH) {
        w->path_fresh = 0;
        w->sel_active = 0;
        w->mouse_sel_dragging = 0;
        if (ev->y < FM_TOP_BAR_H) {
            const char *txt = mui_textbox_get_text(&w->input_box);
            int ax, ay, aw, ah;
            fm_addr_rect(w, &ax, &ay, &aw, &ah);
            int px = ax + 10 + mui_text_width(w->input_prompt);
            int idx = fm_char_index_at(px, ev->x, txt);
            fm_textbox_set_cursor_byte(&w->input_box, idx);
        } else {
            mui_textbox_cursor_end(&w->input_box);
        }
        fm_redraw_topbar(w);
        /* 不 return：继续走右键菜单等后续逻辑 */
    }

    if (w->menu_open) {
        int item = fm_menu_hit(w, ev->x, ev->y);
        w->menu_open = 0;
        if (left && item >= 0) fm_menu_action(w, item);
        else                   fm_redraw(w);
        return;
    }

    /* 侧栏快速访问 */
    int nav = fm_nav_hit(w, ev->x, ev->y);
    if (left && nav >= 0) {
        char dir[128];
        fm_nav_dir(w, nav, dir, sizeof(dir));
        w->nav_sel = nav;
        fm_navigate(w, dir);
        return;
    }
    if (ev->x < FM_SIDEBAR_W) return;

    /* 顶栏：导航按钮 / 命令按钮 / 搜索框 / 地址栏 */
    if (ev->y < FM_TOP_BAR_H) {
        if (!left) return;

        /* 导航按钮：后退 / 前进 / 上一级 / 刷新 */
        int nb = fm_nav_btn_at(ev->x, ev->y);
        if (nb >= 0 && ev->x >= FM_SIDEBAR_W) {
            if (w->input_mode != FM_INPUT_NONE) fm_input_reset(w);
            w->status[0] = '\0';
            if (nb == 0)      fm_hist_go(w, -1);
            else if (nb == 1) fm_hist_go(w, 1);
            else if (nb == 2) fm_go_parent(w);
            else {
                fm_refresh(w);
                fm_redraw(w);
            }
            return;
        }

        /* 命令栏按钮 */
        int cb = fm_cmd_btn_at(w, ev->x, ev->y);
        if (cb >= 0) {
            fm_cmd_click(w, cb);
            return;
        }

        /* 搜索框 */
        int sx, sy, sw, sh;
        fm_search_rect(w, &sx, &sy, &sw, &sh);
        if (ev->x >= sx && ev->x < sx + sw &&
            ev->y >= sy && ev->y < sy + sh) {
            if (w->search_mode && ev->x >= sx + sw - 22) {
                w->search_mode = 0;
                w->search_query[0] = '\0';
                fm_refresh(w);
                fm_redraw(w);
                return;
            }
            fm_input_begin(w, FM_INPUT_SEARCH, "");
            if (w->search_query[0])
                mui_textbox_set_text(&w->input_box, w->search_query);
            mui_textbox_cursor_end(&w->input_box);
            w->path_fresh = 1;
            w->sel_active = 0;
            fm_redraw_topbar(w);
            return;
        }

        /* 地址栏：进入路径编辑 / 定位光标 */
        int ax, ay, aw, ah;
        fm_addr_rect(w, &ax, &ay, &aw, &ah);
        if (ev->x >= ax && ev->x < ax + aw &&
            ev->y >= ay && ev->y < ay + ah) {
            int was_editing = (w->input_mode == FM_INPUT_PATH);
            if (!was_editing) {
                if (w->input_mode != FM_INPUT_NONE) {
                    fm_input_reset(w);
                    w->status[0] = '\0';
                }
                fm_input_begin(w, FM_INPUT_PATH, "");
                mui_textbox_set_text(&w->input_box, w->path);
                mui_textbox_cursor_end(&w->input_box);
                w->path_fresh = 1;
                w->sel_active = 0;
                w->mouse_sel_anchor = 0;
                w->mouse_sel_fresh_enter = 1;
            } else {
                const char *txt = mui_textbox_get_text(&w->input_box);
                int px = ax + 10 + mui_text_width(w->input_prompt);
                int idx = fm_char_index_at(px, ev->x, txt);
                w->mouse_sel_anchor = idx;
                w->sel_start = idx;
                w->sel_end = idx;
                w->mouse_sel_fresh_enter = 0;
            }
            w->mouse_sel_dragging = 1;
            w->mouse_sel_start_x = ev->x;
            w->drag_candidate = 0;
            fm_redraw_topbar(w);
        }
        return;
    }

    /* ============================================================
     * ★ 关键修复②：左键点击文件列表时退出路径编辑；
     *   右键点击文件列表时保留编辑模式（只清全选），
     *   这样关闭右键菜单后仍可继续编辑地址，不会"从头输入"。
     * ============================================================ */
    if (w->input_mode != FM_INPUT_NONE) {
        if (right && w->input_mode == FM_INPUT_PATH) {
            /* 保留 input_mode，path_fresh 已在上方清除 */
        } else {
            fm_input_reset(w);
            w->status[0] = '\0';
            fm_redraw(w);
        }
    }

    if (ev->x >= w->cw - FM_SCROLL_W) {
        if (left) {
            w->scroll.base.hover = 1;
            if (w->scroll.base.on_mouse_down)
                w->scroll.base.on_mouse_down(&w->scroll.base,
                                             ev->x - w->scroll.base.x,
                                             ev->y - w->scroll.base.y, 1);
            if (w->scroll_dirty) {
                w->scroll_dirty = 0;
                fm_sync_scroll_value(w);
                fm_redraw_scroll(w);
            } else {
                fm_setup_surface(w);
                fm_paint_scroll(w);
                fm_publish(w);
            }
            w->drag_candidate = 0;
        }
        return;
    }

    int idx = mui_list_hit(&w->list, ev->x - FM_SIDEBAR_W, ev->y - FM_TOP_BAR_H);

    if (right) {
        if (idx >= 0) {
            if (!mui_list_is_selected(&w->list, idx))
                mui_list_select_only(&w->list, idx);
            w->list.cursor = idx;
            fm_sync_scroll_value(w);
            fm_open_menu(w, idx, ev->x, ev->y);
        } else {
            mui_list_clear_selection(&w->list);
            w->list.cursor = -1;
            fm_sync_scroll_value(w);
            fm_open_menu(w, -1, ev->x, ev->y);
        }
        w->last_click_idx = -1;
        w->drag_candidate = 0;
        return;
    }

    if (!left) return;

    if (idx >= 0) {
        int shift = (mods & WM_MOD_SHIFT) != 0;
        if (shift) {
            mui_list_toggle(&w->list, idx);
        } else if (mui_list_is_selected(&w->list, idx) &&
                   mui_list_selected_count(&w->list) > 1) {
            w->list.cursor = idx;
        } else {
            mui_list_select_only(&w->list, idx);
        }
        fm_sync_scroll_value(w);

        if (!shift && idx == w->last_click_idx &&
            g_tick - w->last_click_tick < 400) {
            w->last_click_idx = -1;
            fm_open_selected(w, (mods & WM_MOD_CTRL) != 0);
            return;
        }

        w->last_click_idx = idx;
        w->last_click_tick = g_tick;
        w->drag_candidate = 1;
        w->drag_moved = 0;
        w->drag_start_x = ev->x;
        w->drag_start_y = ev->y;
        fm_drag_begin(w);
        fm_redraw(w);
    } else {
        mui_list_clear_selection(&w->list);
        w->list.cursor = -1;
        w->last_click_idx = -1;
        w->drag_candidate = 0;
        fm_sync_scroll_value(w);
        fm_redraw(w);
    }
}

#define BMP_MAX_DIM  4096

struct bmp_file_hdr {
    uint16_t magic;
    uint32_t file_size;
    uint16_t reserved1;
    uint16_t reserved2;
    uint32_t data_offset;
} __attribute__((packed));

struct bmp_dib_hdr {
    uint32_t header_size;
    int32_t  width;
    int32_t  height;
    uint16_t planes;
    uint16_t bpp;
    uint32_t compression;
    uint32_t image_size;
    int32_t  x_ppm;
    int32_t  y_ppm;
    uint32_t colors_used;
    uint32_t colors_important;
} __attribute__((packed));

static int decode_bmp_to_fullscreen(const char *path, unsigned int **out) {
    *out = NULL;

    int fd = fs_open(path, FS_O_RDONLY);
    if (fd < 0) return -1;

    struct bmp_file_hdr fh;
    struct bmp_dib_hdr dh;
    uint8_t *src = NULL;

    if (fs_read(fd, &fh, sizeof(fh)) != sizeof(fh)) goto fail;
    if (fh.magic != 0x4D42) goto fail;
    if (fs_read(fd, &dh, sizeof(dh)) != sizeof(dh)) goto fail;
    if (dh.header_size < 40) goto fail;
    if (dh.compression != 0) goto fail;
    if (dh.bpp != 24 && dh.bpp != 32) goto fail;

    int src_w = dh.width;
    int src_h = dh.height < 0 ? -dh.height : dh.height;
    int bottom_up = dh.height > 0;
    if (src_w <= 0 || src_h <= 0 ||
        src_w > BMP_MAX_DIM || src_h > BMP_MAX_DIM) goto fail;

    int src_stride = ((src_w * dh.bpp + 31) / 32) * 4;
    size_t src_size = (size_t)src_stride * src_h;

    src = (uint8_t*)malloc(src_size);
    if (!src) goto fail;

    if (fs_seek(fd, fh.data_offset) < 0) goto fail;
    if (fs_read(fd, src, src_size) != (int)src_size) goto fail;

    unsigned int *dst = (unsigned int*)malloc((size_t)g_W * g_H * 4);
    if (!dst) goto fail;

    int bpp_bytes = dh.bpp / 8;
    for (int dy = 0; dy < g_H; dy++) {
        int sy = dy * src_h / g_H;
        if (bottom_up) sy = src_h - 1 - sy;
        uint8_t *row = src + (size_t)sy * src_stride;
        unsigned int *drow = dst + dy * g_W;

        for (int dx = 0; dx < g_W; dx++) {
            int sx = dx * src_w / g_W;
            uint8_t *p = row + sx * bpp_bytes;
            unsigned int b = p[0];
            unsigned int g = p[1];
            unsigned int r = p[2];
            drow[dx] = (r << 16) | (g << 8) | b;
        }
    }

    free(src);
    fs_close(fd);
    *out = dst;
    return 0;

fail:
    if (src) free(src);
    fs_close(fd);
    return -1;
}

static void ensure_wall_bmp(void) {
    if (g_wall_bmp_state != 0) return;

    if (decode_bmp_to_fullscreen(g_wall_bmp_path, &g_wall_bmp_cache) == 0) {
        g_wall_bmp_state = 1;
        dprintf(2, "desktop: wallpaper loaded from BMP\n");
    } else {
        g_wall_bmp_state = 2;
        dprintf(2, "desktop: no BMP, using gradient\n");
    }
}

static void draw_wallpaper_pixels(void) {
    ensure_wall_bmp();

    if (g_wall_bmp_state == 1 && g_wall_bmp_cache) {
        memcpy(g_wall_pixels, g_wall_bmp_cache, (size_t)g_W * g_H * 4);
        return;
    }

    for (int y = 0; y < g_H; y++) {
        unsigned int c = gfx_lerp(WALL_TOP, WALL_BOTTOM, y, g_H);
        unsigned int *row = g_wall_pixels + y * g_W;
        for (int x = 0; x < g_W; x++) row[x] = c;
    }
}

static void draw_wallpaper(void) {
    draw_wallpaper_pixels();

    draw_all_files();

    if (g_desk_dialog.active) {
        struct mui_surface ws;
        memset(&ws, 0, sizeof(ws));
        ws.pixels = g_wall_pixels;
        ws.w = g_W;
        ws.h = g_H;
        ws.hdr = g_wall_hdr;
        mui_dialog_paint(&g_desk_dialog, &ws, g_W, g_H);
    }

    shm_mark_rect(g_wall_hdr, 0, 0, g_W, g_H);
    shm_publish(g_wall_hdr);
}

/* ---------- 个性化壁纸配置 ---------- */

static void wall_cfg_init(void) {
    const char *home = getenv("USERPROFILE");
    char fallback[128];
    if (!home || !home[0]) {
        snprintf(fallback, sizeof(fallback), "SYS:\\USERS\\%s", "test");
        home = fallback;
    }
    snprintf(g_wall_cfg_path, sizeof(g_wall_cfg_path), "%s\\WALLPAPER.CFG", home);
}

/* 读配置到 out；返回 1 表示读到了非空内容。 */
static int wall_cfg_read(char *out, int out_sz) {
    if (g_wall_cfg_path[0] == '\0') wall_cfg_init();
    if (g_wall_cfg_path[0] == '\0') return 0;

    int fd = fs_open(g_wall_cfg_path, FS_O_RDONLY);
    if (fd < 0) return 0;
    int n = fs_read(fd, out, out_sz - 1);
    fs_close(fd);
    if (n <= 0) return 0;
    out[n] = '\0';

    int end = n;
    while (end > 0 && (out[end - 1] == '\n' || out[end - 1] == '\r' ||
                       out[end - 1] == ' ' || out[end - 1] == '\t'))
        out[--end] = '\0';
    if (!out[0]) return 0;
    for (char *p = out; *p; p++)
        if (*p == '/') *p = '\\';
    return 1;
}

static void wall_apply_path(const char *path) {
    if (!path || !path[0]) return;
    if (g_wall_bmp_cache) { free(g_wall_bmp_cache); g_wall_bmp_cache = NULL; }
    g_wall_bmp_state = 0;

    if (strcmp(path, "DEFAULT") == 0) {
        strncpy(g_wall_bmp_path, "SYS:/SHARE/BACKGROUND.BMP",
                sizeof(g_wall_bmp_path) - 1);
        g_wall_bmp_state = 2;          /* 强制走渐变 */
    } else {
        strncpy(g_wall_bmp_path, path, sizeof(g_wall_bmp_path) - 1);
        g_wall_bmp_path[sizeof(g_wall_bmp_path) - 1] = '\0';
    }
    draw_wallpaper();
}

/* 每 500ms 看一眼配置文件；内容变了就换壁纸。 */
static void wall_poll_config(void) {
    char buf[256];
    if (!wall_cfg_read(buf, sizeof(buf))) return;
    if (strcmp(buf, g_wall_cfg_seen) == 0) return;
    strncpy(g_wall_cfg_seen, buf, sizeof(g_wall_cfg_seen) - 1);
    g_wall_cfg_seen[sizeof(g_wall_cfg_seen) - 1] = '\0';
    wall_apply_path(buf);
}

/* 启动时先应用已保存的壁纸，避免先闪一下默认图。 */
static void wall_config_boot(void) {
    char buf[256];
    if (!wall_cfg_read(buf, sizeof(buf))) return;
    strncpy(g_wall_cfg_seen, buf, sizeof(g_wall_cfg_seen) - 1);
    g_wall_cfg_seen[sizeof(g_wall_cfg_seen) - 1] = '\0';
    if (strcmp(buf, "DEFAULT") == 0) {
        g_wall_bmp_state = 2;
        return;
    }
    strncpy(g_wall_bmp_path, buf, sizeof(g_wall_bmp_path) - 1);
    g_wall_bmp_path[sizeof(g_wall_bmp_path) - 1] = '\0';
}

static void desk_dialog_redraw(void) {
    if (!g_desk_dialog.active) {
        draw_wallpaper();
        return;
    }

    struct mui_surface ws;
    memset(&ws, 0, sizeof(ws));
    ws.pixels = g_wall_pixels;
    ws.w = g_W;
    ws.h = g_H;
    ws.hdr = g_wall_hdr;
    mui_dialog_paint(&g_desk_dialog, &ws, g_W, g_H);
    shm_publish(g_wall_hdr);
}

static void desktop_open_run_dialog(void) {
    if (g_menu_visible) close_menu_request();
    g_run_dialog = 1;
    g_icon_edit_dialog = NULL;
    mui_dialog_open_text(&g_desk_dialog, "Run program", "");
    desk_dialog_redraw();
}

/* ============================================================
 *             Safeguard：桌面上隐藏编译产物（Ctrl+H 切换）
 * ============================================================ */

static int g_show_artifacts = 0;

static int name_ci_equal(const char *a, const char *b) {
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'a' && ca <= 'z') ca -= 32;
        if (cb >= 'a' && cb <= 'z') cb -= 32;
        if (ca != cb) return 0;
        a++; b++;
    }
    return *a == '\0' && *b == '\0';
}

static int name_has_ext_ci(const char *name, const char *ext) {
    int n = (int)strlen(name);
    int m = (int)strlen(ext);
    if (n < m) return 0;
    return name_ci_equal(name + n - m, ext);
}

static int is_build_artifact(const struct fs_entry_info *f) {
    if (f->is_exec) return 1;
    if (f->is_dir) {
        return name_ci_equal(f->name, "BOOT") ||
               name_ci_equal(f->name, "BUILD");
    }
    static const char *exts[] = { ".SO", ".HEX", ".BMP", ".O", ".ELF", ".ISO", ".IMG", ".MAP" };
    for (int i = 0; i < (int)(sizeof(exts) / sizeof(exts[0])); i++) {
        if (name_has_ext_ci(f->name, exts[i])) return 1;
    }
    return 0;
}

static void desk_load_files(void) {
    static struct fs_entry_info all[MAX_DESK_FILES];
    int n = fs_read_dir(g_desktop_path, all, MAX_DESK_FILES);

    g_file_count = 0;
    for (int i = 0; i < n; i++) {
        if (!g_show_artifacts && is_build_artifact(&all[i])) continue;
        g_files[g_file_count++] = all[i];
    }
    calc_desk_cols();
    desk_sel_clear();
    g_last_clicked_file = -1;
}

static void toggle_safeguard(void) {
    if (g_menu_visible) close_menu_request();
    g_show_artifacts = !g_show_artifacts;
    desk_sel_clear();
    g_last_clicked_file = -1;
    desktop_refresh_icons();
}

static void desktop_refresh_icons(void) {
    desk_load_files();
    desk_sel_clear();
    g_last_clicked_file = -1;
    draw_wallpaper();
}

static void wall_open_selected(void) {
    int idx = g_selected_file;
    if (idx < 0 || idx >= g_file_count) idx = desk_sel_first();
    if (idx < 0 || idx >= g_file_count) return;

    char path[256];
    fm_path_join(g_desktop_path, g_files[idx].name, path, sizeof(path));

    if (g_files[idx].is_dir) {
        open_folder_window(path);
    } else if (is_c_source(g_files[idx].name)) {
        open_source_file(path);
    } else if (is_image_file(g_files[idx].name)) {
        open_photo_file(path);
    } else if (g_files[idx].is_exec) {
        exec_elf(path);
    }
}

static void wall_delete_selected(void) {
    if (desk_sel_count() == 0) return;

    for (int i = 0; i < g_file_count; i++) {
        if (!g_sel_mask[i]) continue;
        char path[256];
        fm_path_join(g_desktop_path, g_files[i].name, path, sizeof(path));
        if (fm_remove_recursive(path) >= 0)
            icon_catalog_forget_path(path);
    }

    desk_sel_clear();
    g_last_clicked_file = -1;
    desktop_refresh_icons();
}

static int g_wall_esc_state = 0;
static int g_wall_esc_digit = 0;

static int g_wall_drag_candidate = 0;
static int g_wall_drag_moved = 0;
static int g_wall_drag_x = 0, g_wall_drag_y = 0;

static int wall_hit_icon(int mx, int my) {
    if (mx < ICON_PAD_X || my < ICON_PAD_Y) return -1;

    int col = (mx - ICON_PAD_X) / ICON_CELL_W;
    int row = (my - ICON_PAD_Y) / ICON_CELL_H;
    if (col >= g_desk_cols) return -1;

    int idx = row * g_desk_cols + col;
    if (idx < 0 || idx >= g_file_count) return -1;

    int px = ICON_PAD_X + col * ICON_CELL_W;
    int py = ICON_PAD_Y + row * ICON_CELL_H;
    int ix = px + (ICON_CELL_W - ICON_SIZE) / 2;
    int iy = py;

    if ((mx >= ix && mx < ix + ICON_SIZE && my >= iy && my < iy + ICON_SIZE) ||
        (mx >= px && mx < px + ICON_CELL_W &&
         my >= iy + ICON_SIZE + 4 && my < iy + ICON_SIZE + 20)) {
        return idx;
    }
    return -1;
}

static void wall_drag_begin(void) {
    int n = desk_collect_paths(g_drag_paths, DRAG_MAX);
    if (n <= 0) return;
    g_drag_count = n;
    g_drag_active = 1;
    g_drag_armed = 0;
    g_drag_src_fm = -1;
}

static void handle_wall_event(struct wm_event *ev) {
    if (ev->type == WM_EV_KEY) {
        int key = (int)ev->code;

        /* WM 拦下来的全局热键（Ctrl+Alt+R / Ctrl+Alt+E），桌面不在焦点也能用。 */
        if (ev->extra & WM_MOD_GLOBAL) {
            if (key == 'r' || key == 'R') {
                desktop_open_run_dialog();
            } else if (key == 'e' || key == 'E') {
                if (g_menu_visible) close_menu_request();
                open_folder_window(g_desktop_path);
            }
            return;
        }

        if (!g_desk_dialog.active && (ev->extra & WM_MOD_WIN)) {
            if (key == 'r' || key == 'R') {
                desktop_open_run_dialog();
            } else if (key == 'e' || key == 'E') {
                open_folder_window(g_desktop_path);
            }
            return;
        }

        if (g_desk_dialog.active) {
            /* 优先处理桌面重命名对话框的输入法 */
            if (ime_process_key(&g_desk_ime, key, ev->extra, &g_desk_dialog.input, NULL, NULL)) {
                const char *hint = ime_get_hint(&g_desk_ime);
                strncpy(g_desk_dialog.error, hint, sizeof(g_desk_dialog.error) - 1);
                g_desk_dialog.error[sizeof(g_desk_dialog.error) - 1] = '\0';
                desk_dialog_redraw();
                return;
            }
            /* 正常文本框/对话框按键逻辑 */
            mui_dialog_key(&g_desk_dialog, key, g_tick);
            if (!g_desk_dialog.active) {
                if (g_icon_edit_dialog == &g_desk_dialog) {
                    finish_icon_edit(&g_desk_dialog);
                    if (g_desk_dialog.active) desk_dialog_redraw();
                } else if (g_run_dialog) {
                    char command[MUI_TEXTBOX_MAX_LEN + 1];
                    strncpy(command, mui_textbox_get_text(&g_desk_dialog.input),
                            sizeof(command) - 1);
                    command[sizeof(command) - 1] = '\0';
                    g_run_dialog = 0;
                    if (g_desk_dialog.result > 0 &&
                        desktop_run_dialog_command(command) < 0) {
                        mui_dialog_open_text(&g_desk_dialog, "Run program",
                                             command);
                        strcpy(g_desk_dialog.error, "Could not run program");
                        g_run_dialog = 1;
                        desk_dialog_redraw();
                    } else {
                        draw_wallpaper();
                    }
                } else if (g_desk_dialog.result > 0) {
                    desktop_sync_dialog_rename(&g_desk_dialog);
                    desktop_refresh_icons();
                } else {
                    draw_wallpaper();
                }
            } else {
                desk_dialog_redraw();
            }
            return;
        }

        if (key == 8 && (ev->extra & WM_MOD_CTRL)) {
            toggle_safeguard();
            return;
        }

        if (g_wall_esc_state) {
            if (g_wall_esc_state == 1) {
                if (key == '[') { g_wall_esc_state = 2; return; }
                g_wall_esc_state = 0;
            } else if (g_wall_esc_state == 2) {
                if (key >= '0' && key <= '9') {
                    g_wall_esc_digit = key;
                    g_wall_esc_state = 3;
                } else {
                    g_wall_esc_state = 0;
                }
                return;
            } else {
                g_wall_esc_state = 0;
                if (key == '~' && g_wall_esc_digit == '3') wall_delete_selected();
                return;
            }
        }
        if (key == 27) { g_wall_esc_state = 1; return; }
        if (key == '\r' || key == '\n') wall_open_selected();
        return;
    }

    if (g_desk_dialog.active &&
        (ev->type == WM_EV_MOUSE_DOWN || ev->type == WM_EV_MOUSE_MOVE ||
         ev->type == WM_EV_MOUSE_UP || ev->type == WM_EV_MOUSE_LEAVE ||
         ev->type == WM_EV_WHEEL || ev->type == WM_EV_DROP)) {
        return;
    }

    if (ev->type == WM_EV_DROP) {
        if (g_drag_active) fm_drop_to_dir(NULL, g_desktop_path);
        return;
    }

    if (ev->type == WM_EV_MOUSE_MOVE) {
        if (g_wall_drag_candidate && (ev->code & WM_BTN_LEFT) && !g_wall_drag_moved) {
            int dx = ev->x - g_wall_drag_x;
            int dy = ev->y - g_wall_drag_y;
            if (dx * dx + dy * dy >= 36) {
                g_wall_drag_moved = 1;
                g_drag_armed = 1;
            }
        }
        return;
    }

    if (ev->type == WM_EV_MOUSE_UP && (ev->code & WM_BTN_LEFT)) {
        g_wall_drag_candidate = 0;
        if (g_drag_active && g_drag_src_fm < 0) {
            if (!(ev->extra & WM_MOD_DROP_OUTSIDE)) {
                drag_clear();
            }
        }
        g_wall_drag_moved = 0;
        return;
    }

    if (ev->type == WM_EV_MOUSE_DOWN && (ev->code & WM_BTN_RIGHT)) {
        if (g_drag_active) drag_clear();
        if (g_menu_visible) return;

        int idx = wall_hit_icon(ev->x, ev->y);
        uint8_t old[MAX_DESK_FILES];
        memcpy(old, g_sel_mask, sizeof(old));

        if (idx >= 0) {
            if (!desk_is_selected(idx)) desk_sel_only(idx);
            else                        g_selected_file = idx;
        } else {
            desk_sel_clear();
        }
        redraw_selection_changed(old);
        g_last_clicked_file = -1;

        if (idx >= 0) open_context_item_menu(idx, ev->x, ev->y);
        else          open_context_menu(ev->x, ev->y);
        return;
    }

    if (ev->type != WM_EV_MOUSE_DOWN || ev->code != 1) return;
    if (g_drag_active) drag_clear();

    int hit = wall_hit_icon(ev->x, ev->y);
    int shift = (ev->extra & WM_MOD_SHIFT) != 0;
    int ctrl  = (ev->extra & WM_MOD_CTRL) != 0;
    int toggle = shift || ctrl;
    uint8_t old[MAX_DESK_FILES];
    memcpy(old, g_sel_mask, sizeof(old));

    if (hit >= 0) {
        if (toggle) {
            desk_sel_toggle(hit);
            g_last_clicked_file = -1;
        } else if (!desk_is_selected(hit)) {
            desk_sel_only(hit);
        } else if (desk_sel_count() <= 1) {
            desk_sel_only(hit);
        } else {
            g_selected_file = hit;
        }
    } else {
        desk_sel_clear();
    }
    redraw_selection_changed(old);

    if (hit >= 0 && desk_is_selected(hit)) {
        g_wall_drag_candidate = 1;
        g_wall_drag_moved = 0;
        g_wall_drag_x = ev->x;
        g_wall_drag_y = ev->y;
        wall_drag_begin();

        if (!toggle && hit == g_last_clicked_file &&
            g_tick - g_click_tick < 400) {
            char path[256];
            fm_path_join(g_desktop_path, g_files[hit].name, path,
                         sizeof(path));

            if (g_files[hit].is_dir) {
                open_folder_window(path);
            } else if (is_c_source(g_files[hit].name)) {
                open_source_file(path);
            } else if (is_image_file(g_files[hit].name)) {
                open_photo_file(path);
            } else if (desktop_is_archive_file(g_files[hit].name)) {
                open_archive_tool(path);
            } else if (g_files[hit].is_exec) {
                exec_elf(path);
            }

            uint8_t cur[MAX_DESK_FILES];
            memcpy(cur, g_sel_mask, sizeof(cur));
            desk_sel_clear();
            redraw_selection_changed(cur);
            g_last_clicked_file = -1;
            g_wall_drag_candidate = 0;
        } else {
            g_last_clicked_file = toggle ? -1 : hit;
            g_click_tick = g_tick;
        }
    } else {
        g_wall_drag_candidate = 0;
        g_last_clicked_file = -1;
    }
}

static void draw_window_items(void) {
    int x = WIN_ITEM_X0;
    for (int i = 0; i < g_win_count; i++) {
        if (x + WIN_ITEM_W > panel_volume_x()) break;
        unsigned int bg = g_win_list[i].minimized ? 0x252525 : 0x2D2D2D;
        gfx_fill_rect(g_panel_pixels, g_W, PANEL_H, x, 0, WIN_ITEM_W - 4, PANEL_H, bg);
        if (!g_win_list[i].minimized)
            gfx_fill_rect(g_panel_pixels, g_W, PANEL_H, x + 6,
                          PANEL_H - 2, WIN_ITEM_W - 16, 2, 0x4CC2FF);

        int ix = x + 4;
        int iy = (PANEL_H - 16) / 2;
        
        int fallback = strstr(g_win_list[i].title, "Files") != NULL
            ? MUI_LIST_ICON_DIR : MUI_LIST_ICON_EXEC;
        char image_path[64] = "";
        if (g_win_list[i].image[0])
            fm_path_join("SYS:\\", g_win_list[i].image, image_path,
                         sizeof(image_path));
        icon_draw_small_for_path(image_path, fallback, g_panel_pixels,
                                 g_W, PANEL_H, ix, iy);

        char label[64];
        int k = 0, used = 0;
        const unsigned char *tp = (const unsigned char*)g_win_list[i].title;
        
        int text_x = ix + 16 + 4;
        int max_text_w = WIN_ITEM_W - (text_x - x) - 8;

        while (*tp && k < (int)sizeof(label) - 4) {
            uint32_t cp;
            int clen = ufont_utf8_decode(tp, &cp);
            int cw = wm_font_width((int)cp);
            if (!cw) cw = 8;
            if (used + cw > max_text_w) break;
            memcpy(label + k, tp, clen);
            k += clen; used += cw; tp += clen;
        }
        label[k] = '\0';
        
        gfx_draw_text(g_panel_pixels, g_W, PANEL_H, text_x, (PANEL_H - 16) / 2, label, COL_PANEL_FG, bg);
        
        x += WIN_ITEM_W;
    }
}

static int panel_volume_x(void) {
    int x = g_W - CLOCK_W - VOL_W;
    return x > 0 ? x : 0;
}

/* 系统托盘图标：音量（扬声器 + 声波） */
static void draw_tray_icon_volume(int x, int y) {
    gfx_fill_rect(g_panel_pixels, g_W, PANEL_H, x, y + 4, 4, 6, COL_PANEL_FG);
    gfx_fill_rect(g_panel_pixels, g_W, PANEL_H, x + 3, y + 2, 2, 10, COL_PANEL_FG);
    gfx_fill_rect(g_panel_pixels, g_W, PANEL_H, x + 6, y + 1, 1, 2, COL_PANEL_FG);
    gfx_fill_rect(g_panel_pixels, g_W, PANEL_H, x + 6, y + 7, 1, 2, COL_PANEL_FG);
    gfx_fill_rect(g_panel_pixels, g_W, PANEL_H, x + 8, y - 1, 1, 3, COL_PANEL_FG);
    gfx_fill_rect(g_panel_pixels, g_W, PANEL_H, x + 8, y + 8, 1, 3, COL_PANEL_FG);
}

static void draw_volume_region(void) {
    int x0 = panel_volume_x();
    int width = g_W - CLOCK_W - x0;
    if (width <= 0) return;
    gfx_fill_rect(g_panel_pixels, g_W, PANEL_H, x0, 0,
                  width, PANEL_H, COL_PANEL);
    /* 托盘左分隔线 */
    gfx_fill_rect(g_panel_pixels, g_W, PANEL_H, x0, 6, 1, PANEL_H - 12, 0x3A3A50);

    /* 托盘只保留音量图标（网络信号图标已移除），后面跟百分比读数。 */
    int ix = x0 + 10, iy = (PANEL_H - 10) / 2;
    draw_tray_icon_volume(ix, iy);

    char text[24];
    snprintf(text, sizeof(text), "%d%%", g_volume);
    gfx_draw_text(g_panel_pixels, g_W, PANEL_H, x0 + 24,
                  (PANEL_H - 16) / 2, text, COL_PANEL_FG, COL_PANEL);
}

static void update_volume_display(void) {
    if (!g_panel_hdr) return;
    int x0 = panel_volume_x();
    draw_volume_region();
    shm_mark_rect(g_panel_hdr, x0, 0, g_W - CLOCK_W, PANEL_H);
    shm_publish(g_panel_hdr);
}

static void draw_clock_region(void) {
    int x0 = g_W - CLOCK_W; if (x0 < 0) x0 = 0;
    gfx_fill_rect(g_panel_pixels, g_W, PANEL_H, x0, 0, g_W - x0, PANEL_H, COL_PANEL);

    struct rtc_time t;
    if (rtc_get_time(&t) == 0) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%02d:%02d:%02d", t.hour, t.minute, t.second);
        gfx_draw_text(g_panel_pixels, g_W, PANEL_H, x0 + 4, (PANEL_H - 16) / 2, buf, COL_PANEL_FG, COL_PANEL);
    }
}

/* 任务栏像素缓冲上的图标合成（stride = g_W）。 */
static void panel_blit_icon(int x, int y, const uint32_t *px, int size) {
    struct draw_target t;
    draw_target_init_legacy(&t, g_panel_pixels, (int)g_W, PANEL_H, (int)g_W);
    draw_image_argb(&t, x, y, px, size, size, size);
}

static void draw_panel(void) {
    gfx_fill_rect(g_panel_pixels, g_W, PANEL_H, 0, 0, g_W, PANEL_H, COL_PANEL);
    /* 开始按钮：Win11 风格四格徽标（原来是一行"开始"文字） */
    panel_blit_icon(12, (PANEL_H - 18) / 2, fm_icon_start, 18);
    draw_window_items();
    draw_volume_region();
    draw_clock_region();
    shm_mark_rect(g_panel_hdr, 0, 0, g_W, PANEL_H);
    shm_publish(g_panel_hdr);
}

static void update_clock(void) {
    draw_clock_region();
    int x0 = g_W - CLOCK_W; if (x0 < 0) x0 = 0;
    shm_mark_rect(g_panel_hdr, x0, 0, g_W, PANEL_H);
    shm_publish(g_panel_hdr);
}

#define MENU_STATE_MAIN    0
#define MENU_STATE_POWER   1
#define MENU_STATE_CONTEXT 2
#define MENU_STATE_CONTEXT_ITEM 3
#define MENU_STATE_CONTEXT_MULTI 4
#define MENU_STATE_VOLUME 5
#define MENU_STATE_TASKBAR 6
#define MENU_STATE_TASKBAR_PREVIEW 7
static int g_menu_state = MENU_STATE_MAIN;

#define MAIN_MENU_ITEMS 7
static const char *g_main_labels[MAIN_MENU_ITEMS] = { "\xE7\x94\xB5\xE6\xBA\x90\xE9\x80\x89\xE9\xA1\xB9", "\xE7\xBB\x88\xE7\xAB\xAF", "\xE6\xB5\x8F\xE8\xA7\x88\xE5\x99\xA8", "\xE5\x85\xB3\xE4\xBA\x8E", "\xE8\xAE\xBE\xE7\xBD\xAE", "\xE6\x8E\xA7\xE4\xBB\xB6\xE5\xBA\x93", "Copilot" };
#define POWER_MENU_ITEMS 5
/* 锁定 / 注销 / 切换用户 / 重启 / 关机 */
static const char *g_power_labels[POWER_MENU_ITEMS] = {
    "\xE9\x94\x81\xE5\xAE\x9A",
    "\xE6\xB3\xA8\xE9\x94\x80",
    "\xE5\x88\x87\xE6\x8D\xA2\xE7\x94\xA8\xE6\x88\xB7",
    "\xE9\x87\x8D\xE5\x90\xAF",
    "\xE5\x85\xB3\xE6\x9C\xBA"
};
#define CONTEXT_MENU_ITEMS 4
#define CONTEXT_ITEM_MAX_ITEMS 7
static const char *g_context_labels[CONTEXT_MENU_ITEMS] =
    { "\xE5\x88\xB7\xE6\x96\xB0", "\xE7\xB2\x98\xE8\xB4\xB4", "\xE6\x96\xB0\xE5\xBB\xBA\xE6\x96\x87\xE4\xBB\xB6\xE5\xA4\xB9", "\xE6\x96\xB0\xE5\xBB\xBA\x20\x43\x20\xE6\xBA\x90\xE6\x96\x87\xE4\xBB\xB6" };
static const char *g_context_item_labels[CONTEXT_ITEM_MAX_ITEMS] =
    { "\xE5\xA4\x8D\xE5\x88\xB6", "\xE5\x89\xAA\xE5\x88\x87", "\xE5\x88\xA0\xE9\x99\xA4", "\xE9\x87\x8D\xE5\x91\xBD\xE5\x90\x8D", "7-Zip", "\xE7\xBC\x96\xE8\xAF\x91", "\xE4\xBF\xAE\xE6\x94\xB9\xE5\x9B\xBE\xE6\xA0\x87" };
static const char *g_taskbar_labels[] = { "Close window" };

static int g_context_file = -1;

static int context_item_count(void) {
    int idx = g_context_file;
    if (idx < 0 || idx >= g_file_count) return CONTEXT_MENU_ITEMS;
    if (g_files[idx].is_dir) return 5;
    return is_c_source(g_files[idx].name) ? 7 : 6;
}
#define CONTEXT_MULTI_ITEMS 4
static const char *g_context_multi_labels[CONTEXT_MULTI_ITEMS] =
    { "\xE5\xA4\x8D\xE5\x88\xB6", "\xE5\x89\xAA\xE5\x88\x87", "\xE5\x88\xA0\xE9\x99\xA4", "\xE4\xBF\xAE\xE6\x94\xB9\xE5\x9B\xBE\xE6\xA0\x87" };

static void draw_menu(int hover) {
    gfx_fill_rect(g_menu_pixels, g_menu_w, g_menu_h, 0, 0, g_menu_w, g_menu_h, COL_MENU_BG);
    /* WinUI 3 风格边框，避免深色壁纸下菜单边界不可见 */
    gfx_fill_rect(g_menu_pixels, g_menu_w, g_menu_h, 0, 0, g_menu_w, 1, 0x3D3D3D);
    gfx_fill_rect(g_menu_pixels, g_menu_w, g_menu_h, 0, g_menu_h - 1, g_menu_w, 1, 0x3D3D3D);
    gfx_fill_rect(g_menu_pixels, g_menu_w, g_menu_h, 0, 0, 1, g_menu_h, 0x3D3D3D);
    gfx_fill_rect(g_menu_pixels, g_menu_w, g_menu_h, g_menu_w - 1, 0, 1, g_menu_h, 0x3D3D3D);

    if (g_menu_state == MENU_STATE_TASKBAR_PREVIEW) {
        gfx_draw_text(g_menu_pixels, g_menu_w, g_menu_h, 8, 7,
                      g_preview_title, COL_MENU_FG, COL_MENU_BG);
        gfx_fill_rect(g_menu_pixels, g_menu_w, g_menu_h, 8, 26,
                      PREVIEW_W, PREVIEW_H, 0x101018);
        if (g_preview_buffer_pixels) {
            for (int y = 0; y < PREVIEW_H; y++) {
                memcpy(g_menu_pixels + (y + 26) * g_menu_w + 8,
                       g_preview_buffer_pixels + y * PREVIEW_W,
                       PREVIEW_W * sizeof(unsigned int));
            }
        }
        shm_mark_rect(g_menu_hdr, 0, 0, g_menu_w, g_menu_h);
        shm_publish(g_menu_hdr);
        return;
    }

    if (g_menu_state == MENU_STATE_VOLUME) {
        char text[32];
        snprintf(text, sizeof(text), "Volume: %d%%", g_volume);
        gfx_draw_text(g_menu_pixels, g_menu_w, g_menu_h, 8, 8,
                      text, COL_MENU_FG, COL_MENU_BG);

        int tx = 8, ty = 42, tw = g_menu_w - 16;
        int fill = tw * g_volume / 100;
        gfx_fill_rect(g_menu_pixels, g_menu_w, g_menu_h,
                      tx, ty, tw, 8, 0x3A3A4E);
        if (fill > 0)
            gfx_fill_rect(g_menu_pixels, g_menu_w, g_menu_h,
                          tx, ty, fill, 8, 0x3A6EA5);
        int handle_x = tx + fill - 2;
        if (handle_x < tx) handle_x = tx;
        if (handle_x > tx + tw - 4) handle_x = tx + tw - 4;
        gfx_fill_rect(g_menu_pixels, g_menu_w, g_menu_h,
                      handle_x, ty - 3, 4, 14, 0xFFFFFF);
        shm_mark_rect(g_menu_hdr, 0, 0, g_menu_w, g_menu_h);
        shm_publish(g_menu_hdr);
        return;
    }

    int count;
    const char **labels;
    if (g_menu_state == MENU_STATE_CONTEXT) {
        count = CONTEXT_MENU_ITEMS;
        labels = g_context_labels;
    } else if (g_menu_state == MENU_STATE_CONTEXT_ITEM) {
        count = context_item_count();
        labels = g_context_item_labels;
    } else if (g_menu_state == MENU_STATE_CONTEXT_MULTI) {
        count = CONTEXT_MULTI_ITEMS;
        labels = g_context_multi_labels;
    } else if (g_menu_state == MENU_STATE_TASKBAR) {
        count = 1;
        labels = g_taskbar_labels;
    } else if (g_menu_state == MENU_STATE_MAIN) {
        count = MAIN_MENU_ITEMS;
        labels = g_main_labels;
    } else {
        count = POWER_MENU_ITEMS;
        labels = g_power_labels;
    }

    for (int i = 0; i < count; i++) {
        int y = MENU_PAD + i * MENU_ITEM_H;
        unsigned int bg = (i == hover) ? COL_MENU_HL : COL_MENU_BG;
        if (i == hover) gfx_fill_rect(g_menu_pixels, g_menu_w, g_menu_h, 0, y, g_menu_w, MENU_ITEM_H, bg);
        const char *label = labels[i];
        if (g_menu_state == MENU_STATE_CONTEXT_ITEM &&
            g_context_file >= 0 && g_context_file < g_file_count) {
            int is_source = is_c_source(g_files[g_context_file].name);
            int icon_item = g_files[g_context_file].is_dir ? 4 :
                            (is_source ? 6 : 5);
            if (i == icon_item)
                label = "\xE4\xBF\xAE\xE6\x94\xB9\xE5\x9B\xBE\xE6\xA0\x87";
            else if (!g_files[g_context_file].is_dir && i == 4)
                label = desktop_is_archive_file(g_files[g_context_file].name)
                    ? "Open in 7-Zip" : "Compress (7-Zip)";
        }
        gfx_draw_text(g_menu_pixels, g_menu_w, g_menu_h, 8,
                      y + (MENU_ITEM_H - 16) / 2, label, COL_MENU_FG, bg);
    }
    shm_mark_rect(g_menu_hdr, 0, 0, g_menu_w, g_menu_h);
    shm_publish(g_menu_hdr);
}

static void spawn_term_argv(int cw, int ch, int x, int y,
                            char *const extra[], const char *title) {
    static int term_slot = 0;
    char shm_name[16], ev_name[24];
    snprintf(shm_name, sizeof(shm_name), "term-%d", term_slot);
    snprintf(ev_name, sizeof(ev_name), "wm-term-%d", term_slot);

    int shm_size = shm_total_size(cw, ch);
    int shm_id = sys_shm_open(shm_name, shm_size, 0);
    if (shm_id < 0) return;

    pipe_unlink(ev_name);
    int fds[2];
    if (pipe_named(ev_name, fds) < 0) return;
    pipe_close(fds[0]); pipe_close(fds[1]);

    char arg_w[8], arg_h[8];
    snprintf(arg_w, sizeof(arg_w), "%d", cw);
    snprintf(arg_h, sizeof(arg_h), "%d", ch);

    char *argv[8];
    int n = 0;
    argv[n++] = "TERM";
    argv[n++] = shm_name;
    argv[n++] = arg_w;
    argv[n++] = arg_h;
    argv[n++] = ev_name;
    if (extra) {
        for (int i = 0; extra[i] && n < (int)(sizeof(argv) / sizeof(argv[0])) - 1; i++)
            argv[n++] = extra[i];
    }
    argv[n] = NULL;

    struct spawn_params sp = {
        .size = sizeof(sp), .in_fd = SPAWN_FD_INHERIT, .out_fd = SPAWN_FD_INHERIT, .err_fd = SPAWN_FD_INHERIT,
        .in_pipe = -1, .out_pipe = -1, .err_pipe = -1, .in_pty = -1, .out_pty = -1, .err_pty = -1,
        .flags = 0, .envp = (uint32_t)environ, .out_pid = 0,
        .child_class = CLASS_USER, .child_caps = 0,
    };

    /* 先 spawn TERM，拿到子进程 pid，再创建 WM 窗口。
     * 否则窗口 owner 是 desktop；desktop 被关闭/重启时
     * cleanup_dead_windows() 会把所有已打开的终端一起清掉。 */
    int h = spawn_and_close("SYS:/SYSTEM/BIN/TERM", argv, &sp);
    if (h < 0) {
        sys_shm_unlink(shm_name);
        pipe_unlink(ev_name);
        return;
    }

    struct wm_request req;
    memset(&req, 0, sizeof(req));
    req.magic = WM_MAGIC; req.type = WM_REQ_CREATE; req.kind = WM_KIND_NORMAL;
    req.x = x; req.y = y; req.w = cw; req.h = ch;
    req.owner_pid = sp.out_pid ? sp.out_pid : proc_getpid();
    strncpy(req.shm_name, shm_name, sizeof(req.shm_name) - 1);
    strncpy(req.ev_name, ev_name, sizeof(req.ev_name) - 1);
    strncpy(req.title, title ? title : "Terminal", sizeof(req.title) - 1);
    if (pipe_write(g_inbox_w, &req, sizeof(req)) != sizeof(req)) {
        int ph = proc_open(sp.out_pid, PROC_TERMINATE);
        if (ph >= 0) {
            proc_kill(ph, SIGTERM);
            proc_close(ph);
        }
        sys_shm_unlink(shm_name);
        pipe_unlink(ev_name);
        return;
    }
    term_slot++;
}

static void spawn_term(int cw, int ch, int x, int y) {
    spawn_term_argv(cw, ch, x, y, NULL, "Terminal");
}

static void spawn_netsurf(void) {
    char *argv[] = { "NETSURF", NULL };
    struct spawn_params sp = {
        .size = sizeof(sp), .in_fd = SPAWN_FD_INHERIT,
        .out_fd = SPAWN_FD_INHERIT, .err_fd = SPAWN_FD_INHERIT,
        .in_pipe = -1, .out_pipe = -1, .err_pipe = -1,
        .in_pty = -1, .out_pty = -1, .err_pty = -1,
        .flags = 0, .envp = 0, .out_pid = 0,
        .child_class = CLASS_USER, .child_caps = 0,
    };
    spawn_and_close("SYS:/APPS/NETSURF", argv, &sp);
}

static void spawn_about(void) {
    char *argv[] = { "ABOUT", NULL };
    struct spawn_params sp = {
        .size = sizeof(sp),
        .in_fd = SPAWN_FD_INHERIT,
        .out_fd = SPAWN_FD_INHERIT,
        .err_fd = SPAWN_FD_INHERIT,
        .in_pipe = -1, .out_pipe = -1, .err_pipe = -1,
        .in_pty = -1, .out_pty = -1, .err_pty = -1,
        .flags = 0, .envp = 0, .out_pid = 0,
        .child_class = CLASS_USER, .child_caps = 0,
        /* 关于页可以打开设置，因此同样转交账户管理通道。 */
        .inherit_count = 2,
        .inherit_from = { AUTH_ADMIN_SESSION_REQ_HANDLE,
                          AUTH_ADMIN_SESSION_REP_HANDLE },
        .inherit_to = { AUTH_ADMIN_SESSION_REQ_HANDLE,
                        AUTH_ADMIN_SESSION_REP_HANDLE },
    };
    spawn_and_close("SYS:/APPS/ABOUT", argv, &sp);
}

static void spawn_settings(void) {
    char *argv[] = { "SETTINGS", NULL };
    struct spawn_params sp = {
        .size = sizeof(sp),
        .in_fd = SPAWN_FD_INHERIT,
        .out_fd = SPAWN_FD_INHERIT,
        .err_fd = SPAWN_FD_INHERIT,
        .in_pipe = -1, .out_pipe = -1, .err_pipe = -1,
        .in_pty = -1, .out_pty = -1, .err_pty = -1,
        .flags = 0, .envp = 0, .out_pid = 0,
        .child_class = CLASS_USER, .child_caps = 0,
        /* 把账户管理通道的固定槽位继承给 SETTINGS（只给设置进程）。 */
        .inherit_count = 2,
        .inherit_from = { AUTH_ADMIN_SESSION_REQ_HANDLE,
                          AUTH_ADMIN_SESSION_REP_HANDLE },
        .inherit_to = { AUTH_ADMIN_SESSION_REQ_HANDLE,
                        AUTH_ADMIN_SESSION_REP_HANDLE },
    };
    spawn_and_close("SYS:/SYSTEM/BIN/SETTINGS", argv, &sp);
}

static void spawn_gallery(void) {
    char *argv[] = { "GALLERY", NULL };
    struct spawn_params sp = {
        .size = sizeof(sp),
        .in_fd = SPAWN_FD_INHERIT,
        .out_fd = SPAWN_FD_INHERIT,
        .err_fd = SPAWN_FD_INHERIT,
        .in_pipe = -1, .out_pipe = -1, .err_pipe = -1,
        .in_pty = -1, .out_pty = -1, .err_pty = -1,
        .flags = 0, .envp = 0, .out_pid = 0,
        .child_class = CLASS_USER, .child_caps = 0,
    };
    spawn_and_close("SYS:/SYSTEM/BIN/GALLERY", argv, &sp);
}

static void spawn_copilot(void) {
    char *argv[] = { "COPILOT", NULL };
    struct spawn_params sp = {
        .size = sizeof(sp),
        .in_fd = SPAWN_FD_INHERIT,
        .out_fd = SPAWN_FD_INHERIT,
        .err_fd = SPAWN_FD_INHERIT,
        .in_pipe = -1, .out_pipe = -1, .err_pipe = -1,
        .in_pty = -1, .out_pty = -1, .err_pty = -1,
        .flags = 0, .envp = (uint32_t)environ, .out_pid = 0,
        .child_class = CLASS_USER, .child_caps = 0,
    };
    spawn_and_close("SYS:/SYSTEM/BIN/COPILOT", argv, &sp);
}

static void open_photo_file(const char *path) {
    if (!path || !path[0]) return;
    char *argv[] = { "PHOTOS", (char*)path, NULL };
    struct spawn_params sp = {
        .size = sizeof(sp), .in_fd = SPAWN_FD_INHERIT, .out_fd = SPAWN_FD_INHERIT,
        .err_fd = SPAWN_FD_INHERIT, .in_pipe = -1, .out_pipe = -1, .err_pipe = -1,
        .in_pty = -1, .out_pty = -1, .err_pty = -1, .flags = 0, .envp = (uint32_t)environ,
        .out_pid = 0, .child_class = CLASS_USER, .child_caps = 0,
    };
    spawn_and_close("SYS:/APPS/PHOTOS", argv, &sp);
}

static int open_archive_tool(const char *path) {
    if (!path || !path[0]) return -1;
    char *argv[] = { "7ZGUI", (char*)path, NULL };
    struct spawn_params sp = {
        .size = sizeof(sp),
        .in_fd = SPAWN_FD_INHERIT,
        .out_fd = SPAWN_FD_INHERIT,
        .err_fd = SPAWN_FD_INHERIT,
        .in_pipe = -1, .out_pipe = -1, .err_pipe = -1,
        .in_pty = -1, .out_pty = -1, .err_pty = -1,
        .flags = 0, .envp = 0, .out_pid = 0,
        .child_class = CLASS_USER, .child_caps = 0,
    };
    return spawn_and_close("SYS:/APPS/7ZGUI", argv, &sp);
}

static void open_source_file(const char *path) {
    if (!path || !path[0]) return;

    const char *base = path;
    for (const char *p = path; *p; p++) {
        if (*p == '\\') base = p + 1;
    }
    char title[32];
    snprintf(title, sizeof(title), "Kilo - %s", base);

    char *extra[] = { "SYS:/APPS/KILO", (char*)path, NULL };
    spawn_term_argv(640, 480, 160, 80, extra, title);
}

static void desk_copy_selection(int cut) {
    int n = desk_collect_paths(g_clip_paths, CLIP_MAX);
    if (n <= 0) return;
    g_clip_count = n;
    g_clip_cut = cut;
}

static void desk_start_icon_edit(void) {
    int n = desk_collect_paths(g_icon_edit_targets, ICON_EDIT_MAX);
    int out = 0;
    for (int i = 0; i < g_file_count && out < n; i++) {
        if (!g_sel_mask[i]) continue;
        g_icon_edit_fallbacks[out++] = g_files[i].is_dir
            ? MUI_LIST_ICON_DIR
            : (g_files[i].is_exec ? MUI_LIST_ICON_EXEC :
                                    MUI_LIST_ICON_FILE);
    }
    if (out == 0 && n > 0 && g_selected_file >= 0 &&
        g_selected_file < g_file_count) {
        g_icon_edit_fallbacks[0] = g_files[g_selected_file].is_dir
            ? MUI_LIST_ICON_DIR
            : (g_files[g_selected_file].is_exec ? MUI_LIST_ICON_EXEC :
                                                  MUI_LIST_ICON_FILE);
    }
    begin_icon_edit(&g_desk_dialog, g_desktop_path, g_icon_edit_targets,
                    g_icon_edit_fallbacks, n);
    draw_wallpaper();
}

static void desktop_paste(void) {
    if (g_clip_count <= 0) return;

    int cut = g_clip_cut;
    int done = 0;

    for (int i = 0; i < g_clip_count; i++) {
        const char *src = g_clip_paths[i];
        const char *base = fm_path_base(src);
        if (!base[0]) continue;
        if (fm_path_is_inside(src, g_desktop_path)) continue;

        char src_dir[256];
        fm_path_parent(src, src_dir, sizeof(src_dir));
        if (cut && strcmp(src_dir, g_desktop_path) == 0) continue;

        char dst[256];
        fm_unique_path(g_desktop_path, base, dst, sizeof(dst));

        int r = cut ? fm_rename_path(src, dst) : fm_copy_recursive(src, dst);
        if (r >= 0) done++;
    }

    if (cut && done > 0) g_clip_count = 0;
    desktop_refresh_icons();
}

static void desktop_open_fm_input(int mode) {
    struct fm_win *w = open_folder_window(g_desktop_path);
    if (!w) return;

    fm_input_begin(w, mode, (mode == FM_INPUT_NEWDIR) ? "New Dir: " : "New C: ");
    fm_redraw(w);
}

static void open_start_menu(void) {
    if (g_menu_visible) return;
    g_menu_state = MENU_STATE_MAIN;
    /* 子菜单（电源/会话）比主菜单多一项，弹窗高度按较大者分配。 */
    int rows = MAIN_MENU_ITEMS > POWER_MENU_ITEMS ? MAIN_MENU_ITEMS
                                                  : POWER_MENU_ITEMS;
    g_menu_w = MENU_W; g_menu_h = rows * MENU_ITEM_H + MENU_PAD * 2;
    strcpy(g_menu_shm, "menu-shm");
    char ev_name[24]; strcpy(ev_name, "menu-ev");

    if (wm_create_window("", WM_KIND_POPUP, 4, g_H - PANEL_H - g_menu_h, g_menu_w, g_menu_h,
                         &g_menu_pixels, &g_menu_hdr, g_menu_shm, ev_name, &g_menu_ev) < 0) return;
    draw_menu(-1);
    g_menu_visible = 1;
}

static void open_volume_menu(void) {
    if (g_menu_visible) return;
    g_menu_state = MENU_STATE_VOLUME;
    g_menu_w = 180;
    g_menu_h = 78;
    strcpy(g_menu_shm, "menu-shm");
    char ev_name[24];
    strcpy(ev_name, "menu-ev");

    int x = g_W - CLOCK_W - VOL_W - g_menu_w / 2;
    int y = g_H - PANEL_H - g_menu_h - 2;
    if (x + g_menu_w > g_W) x = g_W - g_menu_w;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (wm_create_window("", WM_KIND_POPUP, x, y, g_menu_w, g_menu_h,
                         &g_menu_pixels, &g_menu_hdr, g_menu_shm, ev_name,
                         &g_menu_ev) < 0)
        return;
    draw_menu(-1);
    g_menu_visible = 1;
}

static int panel_window_index(int x) {
    if (x < WIN_ITEM_X0 || x >= panel_volume_x()) return -1;
    int idx = (x - WIN_ITEM_X0) / WIN_ITEM_W;
    if (idx < 0 || idx >= g_win_count) return -1;
    if (WIN_ITEM_X0 + (idx + 1) * WIN_ITEM_W > panel_volume_x())
        return -1;
    return idx;
}

/* 向 init 提交会话控制请求（锁定 / 注销 / 切换用户）。
 * 句柄 6 是 init 在 spawn DESKTOP 时精确继承下来的匿名管道写端。 */
static void send_session_action(uint32_t action) {
    struct session_ctl_request req;
    req.magic = SESSION_CTL_MAGIC;
    req.action = action;
    pipe_write(SESSION_CTL_HANDLE, &req, sizeof(req));
}

static void send_window_action(uint32_t win_id, uint32_t action) {
    struct wm_action_request req;
    memset(&req, 0, sizeof(req));
    req.magic = WM_MAGIC;
    req.type = WM_REQ_WIN_ACTION;
    req.owner_pid = proc_getpid();
    req.win_id = win_id;
    req.action = action;
    pipe_write(g_inbox_w, &req, sizeof(req));
}

static void request_taskbar_preview(uint32_t win_id) {
    if (!g_preview_buffer_hdr || !g_preview_buffer_shm[0]) return;
    struct wm_preview_request req;
    memset(&req, 0, sizeof(req));
    req.magic = WM_MAGIC;
    req.type = WM_REQ_PREVIEW;
    req.owner_pid = proc_getpid();
    req.win_id = win_id;
    req.width = PREVIEW_W;
    req.height = PREVIEW_H;
    strncpy(req.shm_name, g_preview_buffer_shm, sizeof(req.shm_name) - 1);
    if (pipe_write(g_inbox_w, &req, sizeof(req)) != sizeof(req))
        dprintf(2, "desktop: preview request failed for window %u\n", win_id);
}

static void open_taskbar_preview(uint32_t win_id, int x) {
    if (!win_id || !g_preview_buffer_hdr) return;
    if (g_menu_visible && g_menu_state != MENU_STATE_TASKBAR_PREVIEW) return;
    g_preview_anchor_x = x;

    int index = -1;
    for (int i = 0; i < g_win_count; i++)
        if (g_win_list[i].id == win_id) { index = i; break; }
    if (index < 0) return;

    int popup_x = x - PREVIEW_POPUP_W / 2;
    int popup_y = g_H - PANEL_H - PREVIEW_POPUP_H - 2;
    if (popup_x < 0) popup_x = 0;
    if (popup_x + PREVIEW_POPUP_W > g_W)
        popup_x = g_W - PREVIEW_POPUP_W;
    if (popup_y < 0) popup_y = 0;

    if (!g_menu_visible) {
        g_menu_state = MENU_STATE_TASKBAR_PREVIEW;
        g_menu_w = PREVIEW_POPUP_W;
        g_menu_h = PREVIEW_POPUP_H;
        strcpy(g_menu_shm, "menu-shm");
        char ev_name[24];
        strcpy(ev_name, "menu-ev");
        if (wm_create_window("", WM_KIND_POPUP, popup_x, popup_y,
                             g_menu_w, g_menu_h, &g_menu_pixels, &g_menu_hdr,
                             g_menu_shm, ev_name, &g_menu_ev) < 0)
            return;
        g_menu_visible = 1;
        g_preview_popup_x = popup_x;
    } else if (g_preview_popup_x != popup_x) {
        /* 只更新内容而不移动 POPUP 会导致预览停在上一个任务栏按钮上方。
         * WM 支持移动 POPUP；移动消息是异步的，但内容更新仍写入同一 shm。 */
        struct wm_move_request req;
        memset(&req, 0, sizeof(req));
        req.magic = WM_MAGIC;
        req.type = WM_REQ_MOVE;
        req.owner_pid = proc_getpid();
        strncpy(req.shm_name, g_menu_shm, sizeof(req.shm_name) - 1);
        req.x = popup_x;
        req.y = popup_y;
        if (pipe_write(g_inbox_w, &req, sizeof(req)) == sizeof(req))
            g_preview_popup_x = popup_x;
    }

    if (g_preview_win_id != win_id) {
        g_preview_win_id = win_id;
        strncpy(g_preview_title, g_win_list[index].title,
                sizeof(g_preview_title) - 1);
        g_preview_title[sizeof(g_preview_title) - 1] = '\0';
        memset(g_preview_buffer_pixels, 0,
               PREVIEW_W * PREVIEW_H * sizeof(unsigned int));
        draw_menu(-1);
        request_taskbar_preview(win_id);
    }
    g_preview_close_deadline = 0;
}

static void open_taskbar_context(uint32_t win_id, int x) {
    if (!win_id) return;
    if (g_menu_visible) {
        if (g_menu_state == MENU_STATE_TASKBAR_PREVIEW) {
            g_pending_taskbar_menu_id = win_id;
            g_pending_taskbar_menu_x = x;
            close_menu_request();
        }
        return;
    }

    g_menu_state = MENU_STATE_TASKBAR;
    g_taskbar_context_id = win_id;
    g_menu_w = MENU_W;
    g_menu_h = MENU_ITEM_H + MENU_PAD * 2;
    strcpy(g_menu_shm, "menu-shm");
    char ev_name[24];
    strcpy(ev_name, "menu-ev");
    int popup_x = x - g_menu_w / 2;
    int popup_y = g_H - PANEL_H - g_menu_h - 2;
    if (popup_x < 0) popup_x = 0;
    if (popup_x + g_menu_w > g_W) popup_x = g_W - g_menu_w;
    if (popup_y < 0) popup_y = 0;
    if (wm_create_window("", WM_KIND_POPUP, popup_x, popup_y,
                         g_menu_w, g_menu_h, &g_menu_pixels, &g_menu_hdr,
                         g_menu_shm, ev_name, &g_menu_ev) < 0)
        return;
    draw_menu(-1);
    g_menu_visible = 1;
}

static void open_context_menu(int x, int y) {
    if (g_menu_visible) return;
    g_menu_state = MENU_STATE_CONTEXT;
    g_context_file = -1;
    g_menu_w = MENU_W;
    g_menu_h = CONTEXT_MENU_ITEMS * MENU_ITEM_H + MENU_PAD * 2;
    strcpy(g_menu_shm, "menu-shm");
    char ev_name[24];
    strcpy(ev_name, "menu-ev");

    if (x + g_menu_w > g_W) x = g_W - g_menu_w;
    if (y + g_menu_h > g_H) y = g_H - g_menu_h;
    if (x < 0) x = 0;
    if (y < 0) y = 0;

    if (wm_create_window("", WM_KIND_POPUP, x, y, g_menu_w, g_menu_h,
                         &g_menu_pixels, &g_menu_hdr, g_menu_shm, ev_name, &g_menu_ev) < 0)
        return;
    draw_menu(-1);
    g_menu_visible = 1;
}

static void open_context_item_menu(int file_idx, int x, int y) {
    if (g_menu_visible) return;

    int multi = desk_sel_count() > 1;
    g_menu_state = multi ? MENU_STATE_CONTEXT_MULTI : MENU_STATE_CONTEXT_ITEM;
    g_context_file = file_idx;
    g_menu_w = MENU_W;
    int items = multi ? CONTEXT_MULTI_ITEMS : context_item_count();
    g_menu_h = items * MENU_ITEM_H + MENU_PAD * 2;
    strcpy(g_menu_shm, "menu-shm");
    char ev_name[24];
    strcpy(ev_name, "menu-ev");

    if (x + g_menu_w > g_W) x = g_W - g_menu_w;
    if (y + g_menu_h > g_H) y = g_H - g_menu_h;
    if (x < 0) x = 0;
    if (y < 0) y = 0;

    if (wm_create_window("", WM_KIND_POPUP, x, y, g_menu_w, g_menu_h,
                         &g_menu_pixels, &g_menu_hdr, g_menu_shm, ev_name, &g_menu_ev) < 0)
        return;
    draw_menu(-1);
    g_menu_visible = 1;
}

static void close_menu_request(void) {
    if (!g_menu_visible) return;
    struct wm_destroy_request dr;
    dr.magic = WM_MAGIC; dr.type = WM_REQ_DESTROY; dr.owner_pid = proc_getpid();
    strcpy(dr.shm_name, g_menu_shm);
    pipe_write(g_inbox_w, &dr, sizeof(dr));
}

static int menu_item_count(void) {
    if (g_menu_state == MENU_STATE_CONTEXT) return CONTEXT_MENU_ITEMS;
    if (g_menu_state == MENU_STATE_CONTEXT_ITEM) return context_item_count();
    if (g_menu_state == MENU_STATE_CONTEXT_MULTI) return CONTEXT_MULTI_ITEMS;
    if (g_menu_state == MENU_STATE_TASKBAR) return 1;
    if (g_menu_state == MENU_STATE_MAIN)    return MAIN_MENU_ITEMS;
    if (g_menu_state == MENU_STATE_VOLUME)  return 0;
    return POWER_MENU_ITEMS;
}

static void volume_set_from_x(int x) {
    int track_width = g_menu_w - 16;
    if (track_width < 1) return;
    int position = x - 8;
    if (position < 0) position = 0;
    if (position > track_width) position = track_width;
    int volume = position * 100 / track_width;
    if (audio_set_volume(volume) < 0) return;
    g_volume = volume;
    update_volume_display();
    draw_menu(-1);
}

static int init_preview_buffer(void) {
    snprintf(g_preview_buffer_shm, sizeof(g_preview_buffer_shm),
             "thumb-%d", proc_getpid());
    unsigned int size = shm_total_size(PREVIEW_W, PREVIEW_H);
    int shm_id = sys_shm_open(g_preview_buffer_shm, size, 0);
    if (shm_id < 0) return -1;
    unsigned int addr = sys_mmap(0, size, PROT_READ | PROT_WRITE,
                                 MAP_SHARED, shm_id, 0);
    if ((int)addr <= 0) {
        sys_shm_unlink(g_preview_buffer_shm);
        return -1;
    }

    g_preview_buffer_hdr = (struct shm_hdr*)addr;
    g_preview_buffer_pixels =
        (unsigned int*)(addr + SHM_HDR_SIZE);
    memset(g_preview_buffer_hdr, 0, SHM_HDR_SIZE);
    g_preview_buffer_hdr->cur_x0 = SHM_DIRTY_EMPTY;
    g_preview_buffer_hdr->pub_x0 = SHM_DIRTY_EMPTY;
    memset(g_preview_buffer_pixels, 0,
           PREVIEW_W * PREVIEW_H * sizeof(unsigned int));
    return 0;
}

static void handle_menu_event(struct wm_event *ev) {
    if (ev->type == WM_EV_CLOSE) {
        if (g_menu_hdr) { sys_munmap((unsigned int)g_menu_hdr, shm_total_size(g_menu_w, g_menu_h)); g_menu_hdr = NULL; g_menu_pixels = NULL; }
        sys_shm_unlink(g_menu_shm); pipe_unlink("menu-ev");
        if (g_menu_ev >= 0) { pipe_close(g_menu_ev); g_menu_ev = -1; }
        g_menu_visible = 0;
        g_preview_win_id = 0;
        g_preview_popup_x = -1;
        if (g_pending_taskbar_menu_id) {
            uint32_t win_id = g_pending_taskbar_menu_id;
            int x = g_pending_taskbar_menu_x;
            g_pending_taskbar_menu_id = 0;
            open_taskbar_context(win_id, x);
        }
        return;
    }
    if (g_menu_state == MENU_STATE_TASKBAR_PREVIEW) {
        if (ev->type == WM_EV_MOUSE_ENTER) {
            g_preview_close_deadline = 0;
            return;
        }
        if (ev->type == WM_EV_MOUSE_LEAVE) {
            g_preview_close_deadline = g_tick + 100;
            return;
        }
        if (ev->type == WM_EV_MOUSE_DOWN) {
            if (ev->code & WM_BTN_RIGHT) {
                uint32_t win_id = g_preview_win_id;
                open_taskbar_context(win_id, g_preview_anchor_x);
            } else if (ev->code & WM_BTN_LEFT) {
                uint32_t action = WM_ACTION_RAISE;
                for (int i = 0; i < g_win_count; i++)
                    if (g_win_list[i].id == g_preview_win_id &&
                        g_win_list[i].minimized)
                        action = WM_ACTION_RESTORE;
                send_window_action(g_preview_win_id, action);
                close_menu_request();
            }
            return;
        }
        return;
    }
    if (ev->type == WM_EV_MOUSE_MOVE) {
        if (g_menu_state == MENU_STATE_VOLUME) {
            if (ev->code & WM_BTN_LEFT) volume_set_from_x(ev->x);
            return;
        }
        int rel = ev->y - MENU_PAD;
        int item = (rel >= 0) ? rel / MENU_ITEM_H : -1;
        int count = menu_item_count();
        draw_menu((item >= 0 && item < count) ? item : -1);
        return;
    }
    if (ev->type == WM_EV_MOUSE_DOWN && (ev->code & WM_BTN_LEFT)) {
        if (g_menu_state == MENU_STATE_VOLUME) {
            volume_set_from_x(ev->x);
            return;
        }
        int rel = ev->y - MENU_PAD;
        int item = (rel >= 0) ? rel / MENU_ITEM_H : -1;
        int count = menu_item_count();

        if (item >= 0 && item < count) {
            if (g_menu_state == MENU_STATE_CONTEXT) {
                if (item == 0) {
                    desk_sel_clear();
                    g_last_clicked_file = -1;
                    desktop_refresh_icons();
                } else if (item == 1) {
                    desktop_paste();
                } else if (item == 2) {
                    desktop_open_fm_input(FM_INPUT_NEWDIR);
                } else if (item == 3) {
                    desktop_open_fm_input(FM_INPUT_NEWFILE);
                }
            } else if (g_menu_state == MENU_STATE_CONTEXT_MULTI) {
                if (item == 0)      desk_copy_selection(0);
                else if (item == 1) desk_copy_selection(1);
                else if (item == 2) wall_delete_selected();
                else if (item == 3) desk_start_icon_edit();
            } else if (g_menu_state == MENU_STATE_CONTEXT_ITEM) {
                int idx = g_context_file;
                if (item == 0 || item == 1) {
                    desk_copy_selection(item == 1);
                } else if (item == 2) {
                    wall_delete_selected();
                } else if (item == 3 && idx >= 0 && idx < g_file_count) {
                    mui_dialog_open_rename(&g_desk_dialog, g_desktop_path,
                                           g_files[idx].name);
                    draw_wallpaper();
                } else if (idx >= 0 && idx < g_file_count &&
                           item == (g_files[idx].is_dir ? 4 :
                                    (is_c_source(g_files[idx].name) ? 6 : 5))) {
                    desk_start_icon_edit();
                } else if (item == 4) {
                    if (idx >= 0 && idx < g_file_count && !g_files[idx].is_dir) {
                        char path[256];
                        fm_path_join(g_desktop_path, g_files[idx].name, path,
                                     sizeof(path));
                        if (open_archive_tool(path) < 0)
                            dprintf(2, "desktop: could not start 7-Zip for %s\n",
                                    path);
                    }
                } else if (item == 5 && idx >= 0 && idx < g_file_count &&
                           is_c_source(g_files[idx].name)) {
                    desk_compile_file(idx);
                }
            } else if (g_menu_state == MENU_STATE_TASKBAR) {
                send_window_action(g_taskbar_context_id, WM_ACTION_CLOSE);
            } else if (g_menu_state == MENU_STATE_MAIN) {
                if (item == 0) { g_menu_state = MENU_STATE_POWER; draw_menu(-1); return; }
                else if (item == 1) spawn_term(600, 400, 200, 100);
                else if (item == 2) spawn_netsurf();
                else if (item == 3) spawn_about();
                else if (item == 4) spawn_settings();
                else if (item == 5) spawn_gallery();
                else if (item == 6) spawn_copilot();
            } else {
                /* 会话动作通过 init 继承下来的匿名控制管道提交。 */
                if (item == 0) send_session_action(SESSION_ACT_LOCK);
                else if (item == 1) send_session_action(SESSION_ACT_LOGOUT);
                else if (item == 2) send_session_action(SESSION_ACT_SWITCH);
                else if (item == 3) sys_reboot();
                else if (item == 4) sys_halt();
            }
        }
        close_menu_request();
    }
}

static void handle_panel_event(struct wm_event *ev) {
    if (ev->type == WM_EV_PREVIEW_READY) {
        if (ev->code == g_preview_win_id && g_menu_visible &&
            g_menu_state == MENU_STATE_TASKBAR_PREVIEW)
            draw_menu(-1);
        return;
    }
    if (ev->type == WM_EV_WINDOW_LIST) {
        int n = (int)ev->code; if (n > 8) n = 8;
        g_win_count = n;
        for (int i = 0; i < n; i++) {
            struct wm_window_entry e;
            if (pipe_read(g_panel_ev, &e, sizeof(e)) != sizeof(e)) { g_win_count = i; break; }
            g_win_list[i].id = e.id; g_win_list[i].minimized = e.minimized;
            memcpy(g_win_list[i].title, e.title, 32);
            g_win_list[i].title[31] = '\0';
            memcpy(g_win_list[i].image, e.image, 32);
            g_win_list[i].image[31] = '\0';
        }
        draw_panel();
        if (g_preview_win_id) {
            int found = 0;
            for (int i = 0; i < g_win_count; i++)
                if (g_win_list[i].id == g_preview_win_id) found = 1;
            if (!found) close_menu_request();
        }
        return;
    }
    if (ev->type == WM_EV_MOUSE_ENTER) {
        g_preview_close_deadline = 0;
        return;
    }
    if (ev->type == WM_EV_MOUSE_LEAVE) {
        if (g_menu_visible && g_menu_state == MENU_STATE_TASKBAR_PREVIEW)
            g_preview_close_deadline = g_tick + 100;
        return;
    }
    if (ev->type == WM_EV_MOUSE_MOVE) {
        int idx = panel_window_index(ev->x);
        if (idx >= 0) {
            open_taskbar_preview(g_win_list[idx].id,
                                 WIN_ITEM_X0 + idx * WIN_ITEM_W + WIN_ITEM_W / 2);
        } else if (g_menu_visible && g_menu_state == MENU_STATE_TASKBAR_PREVIEW) {
            g_preview_close_deadline = g_tick + 100;
        }
        return;
    }
    if (ev->type == WM_EV_MOUSE_DOWN && (ev->code & WM_BTN_RIGHT)) {
        int idx = panel_window_index(ev->x);
        if (idx >= 0) {
            open_taskbar_context(g_win_list[idx].id, ev->x);
            return;
        }
    }
    if (ev->type == WM_EV_MOUSE_DOWN && (ev->code & WM_BTN_LEFT)) {
        if (ev->x >= panel_volume_x() &&
            ev->x < g_W - CLOCK_W) {
            /* 托盘只剩音量图标（网络图标已移除），整块区域打开音量面板 */
            open_volume_menu();
            return;
        }
        if (ev->x < WIN_ITEM_X0) { open_start_menu(); return; }
        int idx = panel_window_index(ev->x);
        if (idx >= 0) {
            if (g_menu_visible && g_menu_state == MENU_STATE_TASKBAR_PREVIEW)
                close_menu_request();
            send_window_action(g_win_list[idx].id,
                g_win_list[idx].minimized ? WM_ACTION_RESTORE : WM_ACTION_MINIMIZE);
        }
    }
}

/* ============================================================
 *                          main
 * ============================================================ */

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    uint64_t t0 = tsc_now();

    const char *sw = getenv("SCREEN_W");
    const char *sh = getenv("SCREEN_H");
    g_W = sw ? atoi(sw) : 1024; g_H = sh ? atoi(sh) : 768;
    const char *desktop = getenv("DESKTOP");
    if (desktop && desktop[0] &&
        strlen(desktop) < sizeof(g_desktop_path)) {
        strncpy(g_desktop_path, desktop, sizeof(g_desktop_path) - 1);
        g_desktop_path[sizeof(g_desktop_path) - 1] = '\0';
        for (char *p = g_desktop_path; *p; p++)
            if (*p == '/') *p = '\\';
    } else {
        dprintf(2, "desktop: DESKTOP environment path is missing or too long\n");
    }
    int desktop_dir = fs_opendir(g_desktop_path);
    if (desktop_dir >= 0) {
        fs_closedir(desktop_dir);
    } else {
        dprintf(2, "desktop: cannot open user desktop directory %s\n",
                g_desktop_path);
    }
    const char *home = getenv("HOME");
    if (!home || icon_catalog_configure(home) < 0)
        dprintf(2, "desktop: custom icon catalog is unavailable\n");

    for (int i = 0; i < 1000; i++) {
        g_inbox_w = pipe_open(WM_INBOX_NAME, 1);
        if (g_inbox_w >= 0) break;
        sys_sleep_ms(10);
    }
    if (g_inbox_w < 0) { printf("desktop: wm-inbox open failed\n"); return 1; }
    dprintf(2, "[MARK] desk_inbox: %llu\n", tsc_now() - t0);

    wm_font_load();
    mui_font_load();
    mui_dialog_init(&g_desk_dialog);
    ime_init(&g_desk_ime);
    calc_desk_cols();
    dprintf(2, "[MARK] desk_font: %llu\n", tsc_now() - t0);

    icons_load();
    dprintf(2, "[MARK] desk_icons: %llu\n", tsc_now() - t0);
    if (init_preview_buffer() < 0)
        dprintf(2, "desktop: taskbar previews unavailable\n");

    strcpy(g_wall_shm, "wall-shm");
    char ev_wall[24]; strcpy(ev_wall, "wall-ev");
    if (wm_create_window("", WM_KIND_WALLPAPER, 0, 0, g_W, g_H,
                         &g_wall_pixels, &g_wall_hdr, g_wall_shm, ev_wall, &g_wall_ev) < 0) {
        printf("desktop: wallpaper create failed\n"); return 1;
    }
    dprintf(2, "[MARK] desk_wall_create: %llu\n", tsc_now() - t0);

    desk_load_files();
    wall_config_boot();
    draw_wallpaper();
    dprintf(2, "[MARK] desk_wall_draw: %llu\n", tsc_now() - t0);

    strcpy(g_panel_shm, "panel-shm");
    char ev_panel[24]; strcpy(ev_panel, "panel-ev");
    if (wm_create_window("", WM_KIND_DOCK, 0, g_H - PANEL_H, g_W, PANEL_H,
                         &g_panel_pixels, &g_panel_hdr, g_panel_shm, ev_panel, &g_panel_ev) < 0) {
        printf("desktop: panel create failed\n"); return 1;
    }
    int current_volume = audio_get_volume();
    if (current_volume >= 0 && current_volume <= 100)
        g_volume = current_volume;
    draw_panel(); update_clock();
    dprintf(2, "[MARK] desk_panel: %llu\n", tsc_now() - t0);

    int clock_tick = 0;
    dprintf(2, "[MARK] desk_loop_enter: %llu\n", tsc_now() - t0);
    for (;;) {
        struct wm_event ev;
        while (g_panel_ev >= 0 && pipe_avail(g_panel_ev) >= (int)sizeof(ev)) {
            if (pipe_read(g_panel_ev, &ev, sizeof(ev)) != sizeof(ev)) break;
            handle_panel_event(&ev);
        }
        while (g_wall_ev >= 0 && pipe_avail(g_wall_ev) >= (int)sizeof(ev)) {
            if (pipe_read(g_wall_ev, &ev, sizeof(ev)) != sizeof(ev)) break;
            handle_wall_event(&ev);
        }
        if (g_desk_dialog.active &&
            mui_dialog_tick(&g_desk_dialog, g_tick)) {
            if (g_run_dialog) g_run_dialog = 0;
            draw_wallpaper();
        }
        while (g_menu_ev >= 0 && pipe_avail(g_menu_ev) >= (int)sizeof(ev)) {
            if (pipe_read(g_menu_ev, &ev, sizeof(ev)) != sizeof(ev)) break;
            handle_menu_event(&ev);
        }
        if (g_menu_visible && g_menu_state == MENU_STATE_TASKBAR_PREVIEW &&
            g_preview_close_deadline &&
            (int32_t)(g_tick - g_preview_close_deadline) >= 0) {
            g_preview_close_deadline = 0;
            close_menu_request();
        }
        for (int i = 0; i < MAX_FM_WINDOWS; i++) {
            struct fm_win *w = &g_fm_wins[i];
            if (!w->used) continue;
            while (w->ev >= 0 && pipe_avail(w->ev) >= (int)sizeof(ev)) {
                if (pipe_read(w->ev, &ev, sizeof(ev)) != sizeof(ev)) break;
                handle_fm_event(w, &ev);
            }
            if (w->used && w->dialog.active &&
                mui_dialog_tick(&w->dialog, g_tick)) {
                fm_redraw(w);
            }
            if (w->used) fm_publish(w);
        }

        shm_publish(g_wall_hdr);
        shm_publish(g_panel_hdr);
        shm_publish(g_menu_hdr);

        if (++clock_tick >= 500) {
            clock_tick = 0;
            update_clock();
            wall_poll_config();
            int current_volume = audio_get_volume();
            if (current_volume >= 0 && current_volume <= 100 &&
                current_volume != g_volume) {
                g_volume = current_volume;
                update_volume_display();
            }
        }
        g_tick++;
        sys_sleep_ms(1);
    }
    return 0;
}