#include "methylui/mui_panels.h"
#include "methylui/mui_font.h"
#include <string.h>
#include <stdio.h>

void mui_card(struct mui_surface *s, int x, int y, int w, int h,
              unsigned int bg) {
    mui_draw_rframe(s, x, y, w, h, MUI3_RADIUS_MD, MUI3_COL_STROKE_SOFT, bg);
}

/* ============================================================
 * NavigationView
 * ============================================================ */

#define NAV_ITEM_H 40
#define NAV_TOP    64

static void nav_paint(struct mui_widget *w, struct mui_surface *s,
                      int ax, int ay) {
    struct mui_navigationview *nv = (struct mui_navigationview *)w;
    mui_fill(s, ax, ay, w->w, w->h, MUI3_COL_LAYER);
    mui_fill(s, ax + w->w - 1, ay, 1, w->h, MUI3_COL_DIVIDER);
    mui_draw_icon(s, ax + 16, ay + 14, 20, MUI3_COL_ACCENT,
                  MUI_ICON_GLOBE);
    mui_draw_text_2x(s, ax + 44, ay + 14, nv->header, MUI3_COL_TEXT,
                     MUI3_COL_LAYER);
    for (int i = 0; i < nv->count; i++) {
        int iy = ay + NAV_TOP + i * NAV_ITEM_H;
        if (i == nv->sel) {
            mui_draw_rrect(s, ax + 8, iy + 4, w->w - 16, NAV_ITEM_H - 8,
                           MUI3_RADIUS_SM, MUI3_COL_SELECTED);
            mui_fill(s, ax + 8, iy + 12, 3, NAV_ITEM_H - 24,
                     MUI3_COL_SELECT_BAR);
        } else if (i == nv->hover) {
            mui_draw_rrect(s, ax + 8, iy + 4, w->w - 16, NAV_ITEM_H - 8,
                           MUI3_RADIUS_SM, MUI3_COL_CARD);
        }
        mui_draw_icon(s, ax + 22, iy + 12, 16,
                      i == nv->sel ? MUI3_COL_TEXT : MUI3_COL_TEXT2,
                      nv->items[i].icon);
        mui_text(s, ax + 50, iy + 12, nv->items[i].label,
                 i == nv->sel ? MUI3_COL_TEXT : MUI3_COL_TEXT2,
                 i == nv->sel ? MUI3_COL_SELECTED : MUI3_COL_LAYER);
    }
}

static int nav_row_at(struct mui_navigationview *nv, int y) {
    int rel = y - NAV_TOP;
    if (rel < 0) return -1;
    int idx = rel / NAV_ITEM_H;
    return idx < nv->count ? idx : -1;
}

static void nav_move(struct mui_widget *w, int x, int y) {
    (void)x;
    struct mui_navigationview *nv = (struct mui_navigationview *)w;
    int h = nav_row_at(nv, y);
    if (h != nv->hover) {
        nv->hover = h;
        w->dirty = 1;
    }
}

static void nav_up(struct mui_widget *w, int x, int y, int btn) {
    (void)x;
    struct mui_navigationview *nv = (struct mui_navigationview *)w;
    if (!(btn & 1)) return;
    int idx = nav_row_at(nv, y);
    if (idx < 0 || idx == nv->sel) return;
    nv->sel = idx;
    w->dirty = 1;
    if (nv->on_select) nv->on_select(nv, idx);
}

void mui_navigationview_init(struct mui_navigationview *nv, int x, int y,
                             int w, int h, const char *header) {
    memset(nv, 0, sizeof(*nv));
    mui_widget_init(&nv->base, x, y, w, h);
    nv->base.on_paint = nav_paint;
    nv->base.on_mouse_move = nav_move;
    nv->base.on_mouse_up = nav_up;
    nv->hover = -1;
    if (header) strncpy(nv->header, header, sizeof(nv->header) - 1);
}

void mui_navigationview_add(struct mui_navigationview *nv, int icon,
                            const char *label) {
    if (nv->count >= 8 || !label) return;
    nv->items[nv->count].icon = icon;
    strncpy(nv->items[nv->count].label, label,
            sizeof(nv->items[0].label) - 1);
    nv->count++;
    nv->base.dirty = 1;
}

void mui_navigationview_select(struct mui_navigationview *nv, int index) {
    if (index < 0 || index >= nv->count) return;
    nv->sel = index;
    nv->base.dirty = 1;
}

/* ============================================================
 * TabView
 * ============================================================ */

static int tab_width(struct mui_tabview *tv, int i) {
    return mui_text_width(tv->tabs[i].title) + 40;
}

static int tab_x(struct mui_tabview *tv, int i) {
    int x = 8;
    for (int k = 0; k < i; k++) x += tab_width(tv, k) + 4;
    return x;
}

static void tab_paint(struct mui_widget *w, struct mui_surface *s,
                      int ax, int ay) {
    struct mui_tabview *tv = (struct mui_tabview *)w;
    mui_fill(s, ax, ay, w->w, MUI3_TAB_H, MUI3_COL_LAYER);
    mui_fill(s, ax, ay + MUI3_TAB_H - 1, w->w, 1, MUI3_COL_DIVIDER);
    for (int i = 0; i < tv->count; i++) {
        int tx = ax + tab_x(tv, i);
        int tw = tab_width(tv, i);
        if (i == tv->sel) {
            mui_draw_rrect(s, tx, ay + 4, tw, MUI3_TAB_H - 8,
                           MUI3_RADIUS_SM, MUI3_COL_CARD);
            mui_fill(s, tx + tw / 2 - 10, ay + MUI3_TAB_H - 3, 20, 3,
                     MUI3_COL_ACCENT);
        } else if (i == tv->hover) {
            mui_draw_rrect(s, tx, ay + 4, tw, MUI3_TAB_H - 8,
                           MUI3_RADIUS_SM, MUI3_COL_CARD);
        }
        mui_text(s, tx + 20, ay + (MUI3_TAB_H - MUI_FONT_H) / 2,
                 tv->tabs[i].title,
                 i == tv->sel ? MUI3_COL_TEXT : MUI3_COL_TEXT3,
                 i == tv->sel ? MUI3_COL_CARD : MUI3_COL_LAYER);
    }
}

static int tab_at(struct mui_tabview *tv, int x) {
    for (int i = 0; i < tv->count; i++) {
        int tx = tab_x(tv, i);
        if (x >= tx && x < tx + tab_width(tv, i)) return i;
    }
    return -1;
}

static void tab_move(struct mui_widget *w, int x, int y) {
    (void)y;
    struct mui_tabview *tv = (struct mui_tabview *)w;
    int h = tab_at(tv, x);
    if (h != tv->hover) {
        tv->hover = h;
        w->dirty = 1;
    }
}

static void tab_up(struct mui_widget *w, int x, int y, int btn) {
    (void)y;
    struct mui_tabview *tv = (struct mui_tabview *)w;
    if (!(btn & 1)) return;
    int idx = tab_at(tv, x);
    if (idx < 0 || idx == tv->sel) return;
    tv->sel = idx;
    w->dirty = 1;
    if (tv->on_select) tv->on_select(tv, idx);
}

void mui_tabview_init(struct mui_tabview *tv, int x, int y, int w) {
    memset(tv, 0, sizeof(*tv));
    mui_widget_init(&tv->base, x, y, w, MUI3_TAB_H);
    tv->base.on_paint = tab_paint;
    tv->base.on_mouse_move = tab_move;
    tv->base.on_mouse_up = tab_up;
    tv->hover = -1;
}

void mui_tabview_add(struct mui_tabview *tv, const char *title) {
    if (tv->count >= 8 || !title) return;
    strncpy(tv->tabs[tv->count].title, title,
            sizeof(tv->tabs[0].title) - 1);
    tv->count++;
    tv->base.dirty = 1;
}

void mui_tabview_select(struct mui_tabview *tv, int index) {
    if (index < 0 || index >= tv->count) return;
    tv->sel = index;
    tv->base.dirty = 1;
}

/* ============================================================
 * ListView
 * ============================================================ */

static void listview_paint(struct mui_widget *w, struct mui_surface *s,
                           int ax, int ay) {
    struct mui_listview *lv = (struct mui_listview *)w;
    mui_fill(s, ax, ay, w->w, w->h, MUI3_COL_BG);
    int rows = w->h / lv->row_h;
    for (int i = 0; i < rows; i++) {
        int idx = lv->top + i;
        if (idx >= lv->count) break;
        int ry = ay + i * lv->row_h;
        struct mui_listview_item *it = &lv->items[idx];
        if (idx == lv->sel) {
            mui_draw_rrect(s, ax + 4, ry + 3, w->w - 8, lv->row_h - 6,
                           MUI3_RADIUS_SM, MUI3_COL_SELECTED);
            mui_fill(s, ax + 4, ry + 12, 3, lv->row_h - 24,
                     MUI3_COL_SELECT_BAR);
        } else if (idx == lv->hover) {
            mui_draw_rrect(s, ax + 4, ry + 3, w->w - 8, lv->row_h - 6,
                           MUI3_RADIUS_SM, MUI3_COL_CARD);
        }
        int icon_x = ax + 18;
        if (it->icon) {
            mui_draw_circle(s, icon_x + 10, ry + lv->row_h / 2, 14,
                            0x333333);
            mui_draw_icon(s, icon_x + 2, ry + lv->row_h / 2 - 8, 16,
                          MUI3_COL_TEXT2, it->icon);
        }
        int tx = it->icon ? ax + 50 : ax + 18;
        mui_draw_text_clip(s, tx, ry + 10, w->w - (tx - ax) - 90,
                           it->title, MUI3_COL_TEXT, idx == lv->sel
                           ? MUI3_COL_SELECTED : MUI3_COL_BG);
        if (it->subtitle[0])
            mui_draw_text_clip(s, tx, ry + 28, w->w - (tx - ax) - 90,
                               it->subtitle, MUI3_COL_TEXT3,
                               idx == lv->sel ? MUI3_COL_SELECTED
                                              : MUI3_COL_BG);
        if (it->badge > 0) {
            char b[8];
            snprintf(b, sizeof(b), "%d", it->badge);
            mui_draw_rrect(s, ax + w->w - 74, ry + lv->row_h / 2 - 10,
                           28, 20, 10, MUI3_COL_ACCENT);
            mui_text(s, ax + w->w - 74 + (28 - mui_text_width(b)) / 2,
                     ry + lv->row_h / 2 - 8, b, MUI3_COL_ACCENT_FG,
                     MUI3_COL_ACCENT);
        }
        if (it->trailing[0])
            mui_draw_text_clip(s, ax + w->w - 120, ry + lv->row_h / 2 - 8,
                               100, it->trailing, MUI3_COL_TEXT3,
                               idx == lv->sel ? MUI3_COL_SELECTED
                                              : MUI3_COL_BG);
    }
}

static int listview_row_at(struct mui_listview *lv, int y) {
    int i = y / lv->row_h;
    int idx = lv->top + i;
    return idx < lv->count ? idx : -1;
}

static void listview_move(struct mui_widget *w, int x, int y) {
    (void)x;
    struct mui_listview *lv = (struct mui_listview *)w;
    int h = listview_row_at(lv, y);
    if (h != lv->hover) { lv->hover = h; w->dirty = 1; }
}

static void listview_up(struct mui_widget *w, int x, int y, int btn) {
    (void)x;
    struct mui_listview *lv = (struct mui_listview *)w;
    if (!(btn & 1)) return;
    int idx = listview_row_at(lv, y);
    if (idx < 0) return;
    lv->sel = idx;
    w->dirty = 1;
    if (lv->on_select) lv->on_select(lv, idx);
}

static void listview_wheel(struct mui_widget *w, int delta) {
    struct mui_listview *lv = (struct mui_listview *)w;
    lv->top += delta > 0 ? -1 : 1;
    int rows = w->h / lv->row_h;
    if (lv->top > lv->count - rows) lv->top = lv->count - rows;
    if (lv->top < 0) lv->top = 0;
    w->dirty = 1;
}

void mui_listview_init(struct mui_listview *lv, int x, int y, int w, int h,
                       int row_h) {
    memset(lv, 0, sizeof(*lv));
    mui_widget_init(&lv->base, x, y, w, h);
    lv->base.on_paint = listview_paint;
    lv->base.on_mouse_move = listview_move;
    lv->base.on_mouse_up = listview_up;
    lv->base.on_wheel = listview_wheel;
    lv->row_h = row_h > 0 ? row_h : 56;
    lv->sel = -1;
    lv->hover = -1;
}

void mui_listview_clear(struct mui_listview *lv) {
    lv->count = 0;
    lv->top = 0;
    lv->sel = -1;
    lv->hover = -1;
    lv->base.dirty = 1;
}

int mui_listview_add(struct mui_listview *lv, int icon, const char *title,
                     const char *subtitle, const char *trailing) {
    if (lv->count >= MUI_LV_MAX) return -1;
    int idx = lv->count++;
    struct mui_listview_item *it = &lv->items[idx];
    memset(it, 0, sizeof(*it));
    it->icon = icon;
    if (title) strncpy(it->title, title, sizeof(it->title) - 1);
    if (subtitle) strncpy(it->subtitle, subtitle, sizeof(it->subtitle) - 1);
    if (trailing) strncpy(it->trailing, trailing, sizeof(it->trailing) - 1);
    lv->base.dirty = 1;
    return idx;
}

void mui_listview_select(struct mui_listview *lv, int index) {
    if (index < -1 || index >= lv->count) return;
    lv->sel = index;
    lv->base.dirty = 1;
}

/* ============================================================
 * TreeView
 * ============================================================ */

static void treeview_paint(struct mui_widget *w, struct mui_surface *s,
                           int ax, int ay) {
    struct mui_treeview *tv = (struct mui_treeview *)w;
    mui_fill(s, ax, ay, w->w, w->h, MUI3_COL_BG);
    int rows = w->h / tv->row_h;
    for (int i = 0; i < rows; i++) {
        int idx = tv->top + i;
        if (idx >= tv->count) break;
        int ry = ay + i * tv->row_h;
        struct mui_treenode *n = &tv->nodes[idx];
        if (idx == tv->sel) {
            mui_draw_rrect(s, ax + 4, ry + 3, w->w - 8, tv->row_h - 6,
                           MUI3_RADIUS_SM, MUI3_COL_SELECTED);
            mui_fill(s, ax + 4, ry + 10, 3, tv->row_h - 20,
                     MUI3_COL_SELECT_BAR);
        } else if (idx == tv->hover) {
            mui_draw_rrect(s, ax + 4, ry + 3, w->w - 8, tv->row_h - 6,
                           MUI3_RADIUS_SM, MUI3_COL_CARD);
        }
        int x = ax + 12 + n->depth * 20;
        if (n->has_children)
            mui_draw_icon(s, x, ry + (tv->row_h - 16) / 2, 16,
                          MUI3_COL_TEXT3,
                          n->expanded ? MUI_ICON_CHEVRON_DOWN
                                      : MUI_ICON_CHEVRON_RIGHT);
        x += 24;
        if (n->icon) {
            mui_draw_icon(s, x, ry + (tv->row_h - 16) / 2, 16,
                          MUI3_COL_TEXT2, n->icon);
            x += 24;
        }
        mui_text(s, x, ry + (tv->row_h - MUI_FONT_H) / 2, n->text,
                 MUI3_COL_TEXT, idx == tv->sel ? MUI3_COL_SELECTED
                                               : MUI3_COL_BG);
    }
}

static int treeview_row_at(struct mui_treeview *tv, int y) {
    int i = y / tv->row_h;
    int idx = tv->top + i;
    return idx < tv->count ? idx : -1;
}

static void treeview_move(struct mui_widget *w, int x, int y) {
    (void)x;
    struct mui_treeview *tv = (struct mui_treeview *)w;
    int h = treeview_row_at(tv, y);
    if (h != tv->hover) { tv->hover = h; w->dirty = 1; }
}

static void treeview_up(struct mui_widget *w, int x, int y, int btn) {
    struct mui_treeview *tv = (struct mui_treeview *)w;
    if (!(btn & 1)) return;
    int idx = treeview_row_at(tv, y);
    if (idx < 0) return;
    struct mui_treenode *n = &tv->nodes[idx];
    int cx = 12 + n->depth * 20;
    if (n->has_children && x >= cx && x < cx + 24) {
        n->expanded = !n->expanded;
        w->dirty = 1;
        if (tv->on_toggle) tv->on_toggle(tv, idx);
        return;
    }
    tv->sel = idx;
    w->dirty = 1;
    if (tv->on_select) tv->on_select(tv, idx);
}

static void treeview_wheel(struct mui_widget *w, int delta) {
    struct mui_treeview *tv = (struct mui_treeview *)w;
    tv->top += delta > 0 ? -1 : 1;
    int rows = w->h / tv->row_h;
    if (tv->top > tv->count - rows) tv->top = tv->count - rows;
    if (tv->top < 0) tv->top = 0;
    w->dirty = 1;
}

void mui_treeview_init(struct mui_treeview *tv, int x, int y, int w, int h) {
    memset(tv, 0, sizeof(*tv));
    mui_widget_init(&tv->base, x, y, w, h);
    tv->base.on_paint = treeview_paint;
    tv->base.on_mouse_move = treeview_move;
    tv->base.on_mouse_up = treeview_up;
    tv->base.on_wheel = treeview_wheel;
    tv->row_h = 36;
    tv->sel = -1;
    tv->hover = -1;
}

void mui_treeview_clear(struct mui_treeview *tv) {
    tv->count = 0;
    tv->top = 0;
    tv->sel = -1;
    tv->hover = -1;
    tv->base.dirty = 1;
}

int mui_treeview_add(struct mui_treeview *tv, int depth, int icon,
                     const char *text, int has_children, int expanded,
                     int payload) {
    if (tv->count >= MUI_TV_MAX || !text) return -1;
    int idx = tv->count++;
    struct mui_treenode *n = &tv->nodes[idx];
    memset(n, 0, sizeof(*n));
    n->depth = depth;
    n->icon = icon;
    n->has_children = has_children;
    n->expanded = expanded;
    n->payload = payload;
    strncpy(n->text, text, sizeof(n->text) - 1);
    tv->base.dirty = 1;
    return idx;
}

/* ============================================================
 * ContentDialog
 * ============================================================ */

void mui_contentdialog_open(struct mui_contentdialog *d, const char *title,
                            const char *message, const char *primary,
                            const char *secondary, int password) {
    if (!d) return;
    memset(d, 0, sizeof(*d));
    d->active = 1;
    d->result = 0;
    d->password = password;
    if (title) strncpy(d->title, title, sizeof(d->title) - 1);
    if (message) strncpy(d->message, message, sizeof(d->message) - 1);
    if (primary) strncpy(d->primary, primary, sizeof(d->primary) - 1);
    if (secondary) strncpy(d->secondary, secondary, sizeof(d->secondary) - 1);
}

void mui_contentdialog_close(struct mui_contentdialog *d, int result) {
    if (!d) return;
    d->result = result;
    d->active = 0;
}

static void dialog_geom(struct mui_contentdialog *d, int cw, int ch) {
    d->w = 460;
    d->h = 250;
    d->x = (cw - d->w) / 2;
    d->y = (ch - d->h) / 2;
}

static void dialog_input(struct mui_contentdialog *d, int key) {
    if (key == 8 || key == 127) {
        if (d->len > 0) d->input[--d->len] = 0;
        return;
    }
    if (key >= 32 && key < 127 && d->len < (int)sizeof(d->input) - 1) {
        d->input[d->len++] = (char)key;
        d->input[d->len] = 0;
    }
}

int mui_contentdialog_dispatch(struct mui_contentdialog *d,
                               struct wm_event *ev) {
    if (!d || !d->active) return 0;
    dialog_geom(d, d->cw ? d->cw : 1000, d->ch ? d->ch : 700);
    if (ev->type == WM_EV_KEY) {
        int key = (int)ev->code;
        if (key == 27) mui_contentdialog_close(d, -1);
        else if (key == 13) mui_contentdialog_close(d, 1);
        else dialog_input(d, key);
        return 1;
    }
    if (ev->type == WM_EV_MOUSE_UP && (ev->code & WM_BTN_LEFT)) {
        int bx = d->x + d->w - 16 - 96;
        int by = d->y + d->h - 16 - 32;
        if (ev->x >= bx && ev->x < bx + 96 &&
            ev->y >= by && ev->y < by + 32) {
            mui_contentdialog_close(d, 1);
            return 1;
        }
        if (d->secondary[0]) {
            int sx = bx - 8 - 96;
            if (ev->x >= sx && ev->x < sx + 96 &&
                ev->y >= by && ev->y < by + 32)
                mui_contentdialog_close(d, -1);
        }
    }
    return 1;
}

int mui_contentdialog_paint(struct mui_contentdialog *d,
                            struct mui_surface *s, int cw, int ch) {
    if (!d || !d->active) return 0;
    d->cw = cw;
    d->ch = ch;
    dialog_geom(d, cw, ch);
    mui_fill(s, 0, 0, cw, ch, MUI3_COL_SCRIM);
    mui_draw_shadow(s, d->x + 6, d->y + 6, d->w - 12, d->h - 12,
                    MUI3_RADIUS_LG, 5);
    mui_draw_rframe(s, d->x, d->y, d->w, d->h, MUI3_RADIUS_LG,
                    MUI3_COL_STROKE, MUI3_COL_FLYOUT);
    mui_draw_text_2x(s, d->x + 24, d->y + 18, d->title, MUI3_COL_TEXT,
                     MUI3_COL_FLYOUT);
    mui_draw_text_clip(s, d->x + 24, d->y + 58, d->w - 48, d->message,
                       MUI3_COL_TEXT2, MUI3_COL_FLYOUT);
    int ix = d->x + 24, iy = d->y + 96, iw = d->w - 48, ih = 36;
    mui_draw_rframe(s, ix, iy, iw, ih, MUI3_RADIUS_SM,
                    MUI3_COL_ACCENT, MUI3_COL_INPUT);
    char shown[128];
    if (d->password && !d->show_password) {
        int n = d->len < (int)sizeof(shown) - 1 ? d->len
                                                : (int)sizeof(shown) - 1;
        for (int i = 0; i < n; i++) shown[i] = '*';
        shown[n] = 0;
    } else {
        strncpy(shown, d->input, sizeof(shown) - 1);
        shown[sizeof(shown) - 1] = 0;
    }
    mui_text(s, ix + 10, iy + (ih - MUI_FONT_H) / 2,
             shown[0] ? shown : (d->password ? "请输入密码" : "请输入内容"),
             shown[0] ? MUI3_COL_TEXT : MUI3_COL_TEXT3,
             MUI3_COL_INPUT);
    int caret_x = ix + 10 + mui_text_width(shown);
    if (caret_x < ix + iw - 40)
        mui_fill(s, caret_x, iy + 8, 1, ih - 16, MUI3_COL_TEXT);

    int bx = d->x + d->w - 16 - 96;
    int by = d->y + d->h - 16 - 32;
    if (d->secondary[0]) {
        int sx = bx - 8 - 96;
        mui_draw_rframe(s, sx, by, 96, 32, MUI3_RADIUS_SM,
                        MUI3_COL_STROKE, MUI3_COL_CARD);
        mui_text(s, sx + (96 - mui_text_width(d->secondary)) / 2,
                 by + (32 - MUI_FONT_H) / 2, d->secondary, MUI3_COL_TEXT,
                 MUI3_COL_CARD);
    }
    mui_draw_rrect(s, bx, by, 96, 32, MUI3_RADIUS_SM, MUI3_COL_ACCENT);
    mui_text(s, bx + (96 - mui_text_width(d->primary)) / 2,
             by + (32 - MUI_FONT_H) / 2, d->primary, MUI3_COL_ACCENT_FG,
             MUI3_COL_ACCENT);
    return 1;
}

const char *mui_contentdialog_text(struct mui_contentdialog *d) {
    return d ? d->input : "";
}

/* ============================================================
 * TeachingTip
 * ============================================================ */

void mui_teachingtip_open(struct mui_teachingtip *tt, int x, int y,
                          int icon, const char *title, const char *body) {
    if (!tt) return;
    memset(tt, 0, sizeof(*tt));
    tt->active = 1;
    tt->x = x; tt->y = y;
    tt->w = 320; tt->h = 120;
    tt->icon = icon;
    if (title) strncpy(tt->title, title, sizeof(tt->title) - 1);
    if (body) strncpy(tt->body, body, sizeof(tt->body) - 1);
}

void mui_teachingtip_close(struct mui_teachingtip *tt) {
    if (tt) tt->active = 0;
}

int mui_teachingtip_dispatch(struct mui_teachingtip *tt,
                             struct wm_event *ev) {
    if (!tt || !tt->active) return 0;
    if (ev->type == WM_EV_KEY && ev->code == 27) {
        tt->active = 0;
        return 1;
    }
    if (ev->type == WM_EV_MOUSE_UP && (ev->code & WM_BTN_LEFT)) {
        int in = ev->x >= tt->x && ev->x < tt->x + tt->w &&
                 ev->y >= tt->y && ev->y < tt->y + tt->h;
        if (!in || (ev->x >= tt->x + tt->w - 32 &&
                    ev->y < tt->y + 36))
            tt->active = 0;
        return 1;
    }
    return 1;
}

int mui_teachingtip_paint(struct mui_teachingtip *tt,
                          struct mui_surface *s) {
    if (!tt || !tt->active) return 0;
    mui_draw_shadow(s, tt->x + 4, tt->y + 4, tt->w - 8, tt->h - 8,
                    MUI3_RADIUS_MD, 4);
    mui_draw_rframe(s, tt->x, tt->y, tt->w, tt->h, MUI3_RADIUS_MD,
                    MUI3_COL_STROKE, MUI3_COL_FLYOUT);
    if (tt->icon) {
        mui_draw_circle(s, tt->x + 26, tt->y + 26, 12, MUI3_COL_ACCENT);
        mui_draw_icon(s, tt->x + 18, tt->y + 18, 16, MUI3_COL_ACCENT_FG,
                      tt->icon);
    }
    mui_text(s, tt->x + 48, tt->y + 18, tt->title, MUI3_COL_TEXT,
             MUI3_COL_FLYOUT);
    mui_draw_text_clip(s, tt->x + 20, tt->y + 46, tt->w - 40, tt->body,
                       MUI3_COL_TEXT2, MUI3_COL_FLYOUT);
    mui_draw_icon(s, tt->x + tt->w - 26, tt->y + 12, 16, MUI3_COL_TEXT3,
                  MUI_ICON_CLOSE);
    return 1;
}

/* ============================================================
 * MenuFlyout
 * ============================================================ */

void mui_menuflyout_init(struct mui_menuflyout *mf) {
    memset(mf, 0, sizeof(*mf));
    mf->w = 240;
    mf->hover = -1;
}

void mui_menuflyout_add(struct mui_menuflyout *mf, int icon,
                        const char *label) {
    if (mf->count >= 8 || !label) return;
    mf->icons[mf->count] = icon;
    strncpy(mf->labels[mf->count], label,
            sizeof(mf->labels[0]) - 1);
    mf->count++;
}

void mui_menuflyout_open(struct mui_menuflyout *mf, int x, int y) {
    mf->active = 1;
    mf->x = x; mf->y = y;
    mf->h = mf->count * 36 + 8;
    mf->hover = -1;
}

void mui_menuflyout_close(struct mui_menuflyout *mf) {
    mf->active = 0;
}

static int menuflyout_item_at(struct mui_menuflyout *mf, int x, int y) {
    if (!mf->active) return -1;
    if (x < mf->x || x >= mf->x + mf->w ||
        y < mf->y + 4 || y >= mf->y + mf->h - 4) return -1;
    int idx = (y - mf->y - 4) / 36;
    return idx < mf->count ? idx : -1;
}

int mui_menuflyout_dispatch(struct mui_menuflyout *mf, struct wm_event *ev) {
    if (!mf || !mf->active) return 0;
    if (ev->type == WM_EV_MOUSE_MOVE) {
        int idx = menuflyout_item_at(mf, ev->x, ev->y);
        mf->hover = idx;
        return 1;
    }
    if (ev->type == WM_EV_MOUSE_UP && (ev->code & WM_BTN_LEFT)) {
        int idx = menuflyout_item_at(mf, ev->x, ev->y);
        if (idx >= 0) {
            if (mf->on_select) mf->on_select(mf, idx);
        }
        mf->active = 0;
        return 1;
    }
    if (ev->type == WM_EV_KEY && ev->code == 27) {
        mf->active = 0;
        return 1;
    }
    return 1;
}

int mui_menuflyout_paint(struct mui_menuflyout *mf, struct mui_surface *s) {
    if (!mf || !mf->active) return 0;
    mui_draw_shadow(s, mf->x + 3, mf->y + 3, mf->w - 6, mf->h - 6,
                    MUI3_RADIUS_MD, 4);
    mui_draw_rframe(s, mf->x, mf->y, mf->w, mf->h, MUI3_RADIUS_MD,
                    MUI3_COL_STROKE, MUI3_COL_FLYOUT);
    for (int i = 0; i < mf->count; i++) {
        int iy = mf->y + 4 + i * 36;
        if (i == mf->hover) {
            mui_draw_rrect(s, mf->x + 4, iy + 2, mf->w - 8, 32,
                           MUI3_RADIUS_SM, MUI3_COL_SELECTED);
            mui_fill(s, mf->x + 4, iy + 9, 3, 18, MUI3_COL_SELECT_BAR);
        }
        if (mf->icons[i])
            mui_draw_icon(s, mf->x + 16, iy + 10, 16, MUI3_COL_TEXT2,
                          mf->icons[i]);
        mui_text(s, mf->x + 44, iy + 10, mf->labels[i], MUI3_COL_TEXT,
                 i == mf->hover ? MUI3_COL_SELECTED : MUI3_COL_FLYOUT);
    }
    return 1;
}
