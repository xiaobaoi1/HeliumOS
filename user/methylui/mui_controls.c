#include "methylui/mui_controls.h"
#include <string.h>
#include <stdio.h>

/* ---------------- Button ---------------- */

static void button_paint(struct mui_widget *w, struct mui_surface *s,
                         int ax, int ay) {
    struct mui_button *b = (struct mui_button *)w;
    unsigned int bg, fg, stroke = 0;
    if (w->disabled) {
        bg = MUI3_COL_CARD; fg = MUI3_COL_DISABLED;
    } else if (b->style == MUI_BTN_ACCENT) {
        bg = w->pressed ? MUI3_COL_ACCENT_PRESS :
             w->hover   ? MUI3_COL_ACCENT_HOVER : MUI3_COL_ACCENT;
        fg = MUI3_COL_ACCENT_FG;
    } else if (b->style == MUI_BTN_SUBTLE) {
        bg = w->pressed ? MUI3_COL_CARD_PRESS :
             w->hover   ? MUI3_COL_CARD_HOVER : MUI3_COL_LAYER;
        fg = MUI3_COL_TEXT;
    } else if (b->style == MUI_BTN_HYPERLINK) {
        bg = 0; fg = w->hover ? MUI3_COL_ACCENT_HOVER : MUI3_COL_ACCENT;
    } else {
        bg = w->pressed ? MUI3_COL_CARD_PRESS :
             w->hover   ? MUI3_COL_CARD_HOVER : MUI3_COL_CARD;
        fg = MUI3_COL_TEXT;
        stroke = MUI3_COL_STROKE;
    }

    if (b->style == MUI_BTN_HYPERLINK) {
        mui_fill(s, ax, ay, w->w, w->h, MUI3_COL_BG);
    } else {
        mui_draw_rrect(s, ax, ay, w->w, w->h, MUI3_RADIUS_SM, bg);
        if (stroke)
            mui_draw_rframe(s, ax, ay, w->w, w->h, MUI3_RADIUS_SM,
                            stroke, bg);
    }

    int tw = mui_text_width(b->text);
    int iw = b->icon ? 16 + 8 : 0;
    int x = ax + (w->w - tw - iw) / 2;
    int ty = ay + (w->h - MUI_FONT_H) / 2;

    /* 焦点框必须在文字之前绘制：mui_draw_rframe 会填充内部，
     * 若放在文字之后会把强调按钮的文字擦掉（按下获得焦点时消失）。 */
    if (w->focused && b->style != MUI_BTN_HYPERLINK) {
        mui_draw_rframe(s, ax + 2, ay + 2, w->w - 4, w->h - 4,
                        MUI3_RADIUS_SM, MUI3_COL_ACCENT, bg);
    }

    if (b->icon) {
        mui_draw_icon(s, x, ay + (w->h - 16) / 2, 16, fg, b->icon);
        x += iw;
    }
    mui_text(s, x, ty, b->text, fg, bg);
    if (b->style == MUI_BTN_HYPERLINK &&
        (w->hover || w->focused)) {
        mui_fill(s, x, ty + MUI_FONT_H, tw, 1, fg);
    }
}

static void button_up(struct mui_widget *w, int x, int y, int btn) {
    (void)x; (void)y;
    struct mui_button *b = (struct mui_button *)w;
    if (btn & 1 && b->on_click) b->on_click(b);
}

void mui_button_init(struct mui_button *b, int x, int y, int w, int h,
                     const char *text, int style) {
    memset(b, 0, sizeof(*b));
    mui_widget_init(&b->base, x, y, w, h);
    b->base.on_paint = button_paint;
    b->base.on_mouse_up = button_up;
    b->base.focusable = 1;
    b->style = style;
    if (text) strncpy(b->text, text, sizeof(b->text) - 1);
}

void mui_button_set_text(struct mui_button *b, const char *text) {
    if (!text) text = "";
    strncpy(b->text, text, sizeof(b->text) - 1);
    b->text[sizeof(b->text) - 1] = 0;
    b->base.dirty = 1;
}

/* ---------------- CheckBox ---------------- */

static void checkbox_paint(struct mui_widget *w, struct mui_surface *s,
                           int ax, int ay) {
    struct mui_checkbox *c = (struct mui_checkbox *)w;
    int cy = ay + (w->h - MUI3_CHECK_SIZE) / 2;
    unsigned int bg = c->checked ? MUI3_COL_ACCENT : MUI3_COL_INPUT;
    unsigned int stroke = c->checked ? MUI3_COL_ACCENT : MUI3_COL_STROKE;
    if (w->hover) bg = c->checked ? MUI3_COL_ACCENT_HOVER : MUI3_COL_CARD_HOVER;
    mui_draw_rframe(s, ax, cy, MUI3_CHECK_SIZE, MUI3_CHECK_SIZE,
                    MUI3_RADIUS_SM, stroke, bg);
    if (c->checked)
        mui_draw_icon(s, ax + 2, cy + 2, 16, MUI3_COL_ACCENT_FG,
                      MUI_ICON_CHECK);
    mui_text(s, ax + MUI3_CHECK_SIZE + 12, ay + (w->h - MUI_FONT_H) / 2,
             c->text, w->disabled ? MUI3_COL_DISABLED : MUI3_COL_TEXT,
             MUI3_COL_BG);
}

static void checkbox_up(struct mui_widget *w, int x, int y, int btn) {
    (void)x; (void)y;
    struct mui_checkbox *c = (struct mui_checkbox *)w;
    if (!(btn & 1) || w->disabled) return;
    c->checked = !c->checked;
    w->dirty = 1;
    if (c->on_change) c->on_change(c);
}

void mui_checkbox_init(struct mui_checkbox *c, int x, int y, int w,
                       const char *text) {
    memset(c, 0, sizeof(*c));
    mui_widget_init(&c->base, x, y, w, 32);
    c->base.on_paint = checkbox_paint;
    c->base.on_mouse_up = checkbox_up;
    c->base.focusable = 1;
    if (text) strncpy(c->text, text, sizeof(c->text) - 1);
}

void mui_checkbox_set_checked(struct mui_checkbox *c, int checked) {
    c->checked = checked ? 1 : 0;
    c->base.dirty = 1;
}

/* ---------------- Radio ---------------- */

static void radio_paint(struct mui_widget *w, struct mui_surface *s,
                        int ax, int ay) {
    struct mui_radio *r = (struct mui_radio *)w;
    int cy = ay + w->h / 2;
    unsigned int ring = r->checked ? MUI3_COL_ACCENT : MUI3_COL_STROKE;
    mui_draw_ring(s, ax + 10, cy, 9, 2, ring);
    if (r->checked) mui_draw_circle(s, ax + 10, cy, 4, MUI3_COL_ACCENT);
    mui_text(s, ax + 28, ay + (w->h - MUI_FONT_H) / 2, r->text,
             w->disabled ? MUI3_COL_DISABLED : MUI3_COL_TEXT, MUI3_COL_BG);
}

static void radio_up(struct mui_widget *w, int x, int y, int btn) {
    (void)x; (void)y;
    struct mui_radio *r = (struct mui_radio *)w;
    if (!(btn & 1) || w->disabled) return;
    r->checked = 1;
    w->dirty = 1;
    if (r->on_change) r->on_change(r);
}

void mui_radio_init(struct mui_radio *r, int x, int y, int w,
                    const char *text) {
    memset(r, 0, sizeof(*r));
    mui_widget_init(&r->base, x, y, w, 32);
    r->base.on_paint = radio_paint;
    r->base.on_mouse_up = radio_up;
    r->base.focusable = 1;
    if (text) strncpy(r->text, text, sizeof(r->text) - 1);
}

void mui_radio_set_checked(struct mui_radio *r, int checked) {
    r->checked = checked ? 1 : 0;
    r->base.dirty = 1;
}

/* ---------------- ToggleSwitch ---------------- */

static void toggle_paint(struct mui_widget *w, struct mui_surface *s,
                         int ax, int ay) {
    struct mui_toggle *t = (struct mui_toggle *)w;
    int ty = ay + (w->h - MUI3_TOGGLE_H) / 2;
    unsigned int track = t->on
        ? (w->hover ? MUI3_COL_ACCENT_HOVER : MUI3_COL_ACCENT)
        : (w->hover ? 0x4A4A4A : MUI3_COL_STROKE);
    mui_draw_rrect(s, ax, ty, MUI3_TOGGLE_W, MUI3_TOGGLE_H,
                   MUI3_TOGGLE_H / 2, track);
    int kx = t->on ? ax + MUI3_TOGGLE_W - 10 : ax + 10;
    mui_draw_circle(s, kx, ty + MUI3_TOGGLE_H / 2, 7,
                    t->on ? MUI3_COL_ACCENT_FG : MUI3_COL_TEXT);
    mui_text(s, ax + MUI3_TOGGLE_W + 12, ay + (w->h - MUI_FONT_H) / 2,
             t->text, MUI3_COL_TEXT2, MUI3_COL_BG);
}

static void toggle_up(struct mui_widget *w, int x, int y, int btn) {
    (void)x; (void)y;
    struct mui_toggle *t = (struct mui_toggle *)w;
    if (!(btn & 1) || w->disabled) return;
    t->on = !t->on;
    w->dirty = 1;
    if (t->on_change) t->on_change(t);
}

void mui_toggle_init(struct mui_toggle *t, int x, int y, int w,
                     const char *text) {
    memset(t, 0, sizeof(*t));
    mui_widget_init(&t->base, x, y, w, 32);
    t->base.on_paint = toggle_paint;
    t->base.on_mouse_up = toggle_up;
    t->base.focusable = 1;
    if (text) strncpy(t->text, text, sizeof(t->text) - 1);
}

void mui_toggle_set(struct mui_toggle *t, int on) {
    t->on = on ? 1 : 0;
    t->base.dirty = 1;
}

/* ---------------- Slider ---------------- */

static int slider_track_w(struct mui_slider *s) {
    return s->base.w - 20;
}

static void slider_set_from_x(struct mui_slider *s, int lx) {
    int tw = slider_track_w(s);
    int v = s->min;
    if (tw > 0) {
        int x = lx - 10;
        if (x < 0) x = 0;
        if (x > tw) x = tw;
        v = s->min + (s->max - s->min) * x / tw;
    }
    if (v == s->value) return;
    s->value = v;
    s->base.dirty = 1;
    if (s->on_change) s->on_change(s);
}

static void slider_paint(struct mui_widget *w, struct mui_surface *s,
                         int ax, int ay) {
    struct mui_slider *sl = (struct mui_slider *)w;
    int tw = slider_track_w(sl);
    int cy = ay + w->h / 2;
    int x = ax + 10;
    mui_draw_rrect(s, x, cy - 2, tw, 4, 2, MUI3_COL_STROKE);
    int range = sl->max - sl->min;
    int fill = range > 0 ? (sl->value - sl->min) * tw / range : 0;
    if (fill > 0)
        mui_draw_rrect(s, x, cy - 2, fill, 4, 2, MUI3_COL_ACCENT);
    int kx = x + fill;
    mui_draw_circle(s, kx, cy, w->hover || w->focused ? 9 : 7,
                    MUI3_COL_TEXT);
    mui_draw_ring(s, kx, cy, 9, 2, MUI3_COL_ACCENT);
}

static void slider_down(struct mui_widget *w, int x, int y, int btn) {
    (void)y;
    if (!(btn & 1)) return;
    slider_set_from_x((struct mui_slider *)w, x);
}

static void slider_move(struct mui_widget *w, int x, int y) {
    (void)y;
    struct mui_slider *s = (struct mui_slider *)w;
    if (w->pressed) slider_set_from_x(s, x);
}

static void slider_key(struct mui_widget *w, int key) {
    struct mui_slider *s = (struct mui_slider *)w;
    if (key == 37) { if (s->value > s->min) s->value--; }
    else if (key == 39) { if (s->value < s->max) s->value++; }
    else return;
    w->dirty = 1;
    if (s->on_change) s->on_change(s);
}

void mui_slider_init(struct mui_slider *s, int x, int y, int w,
                     int min, int max, int value) {
    memset(s, 0, sizeof(*s));
    mui_widget_init(&s->base, x, y, w, 32);
    s->base.on_paint = slider_paint;
    s->base.on_mouse_down = slider_down;
    s->base.on_mouse_move = slider_move;
    s->base.on_key = slider_key;
    s->base.focusable = 1;
    s->min = min; s->max = max; s->value = value;
}

void mui_slider_set_value(struct mui_slider *s, int value) {
    if (value < s->min) value = s->min;
    if (value > s->max) value = s->max;
    s->value = value;
    s->base.dirty = 1;
}

/* ---------------- Progress ---------------- */

static void progress_paint(struct mui_widget *w, struct mui_surface *s,
                           int ax, int ay) {
    struct mui_progress *p = (struct mui_progress *)w;
    if (p->indeterminate) {
        int seg = w->w / 3;
        int off = (w->w - seg) / 2;
        mui_draw_rrect(s, ax, ay + w->h / 2 - 2, w->w, 4, 2, MUI3_COL_STROKE);
        mui_draw_rrect(s, ax + off, ay + w->h / 2 - 2, seg, 4, 2,
                       MUI3_COL_ACCENT);
        return;
    }
    if (p->ring) {
        int r = (w->w < w->h ? w->w : w->h) / 2 - 2;
        int cx = ax + w->w / 2, cy = ay + w->h / 2;
        mui_draw_ring(s, cx, cy, r, 4, MUI3_COL_STROKE);
        static const signed char dir[24][2] = {
            { 0,-100 }, { 26,-97 }, { 50,-87 }, { 71,-71 },
            { 87,-50 }, { 97,-26 }, { 100,0 }, { 97,26 },
            { 87,50 },  { 71,71 },  { 50,87 }, { 26,97 },
            { 0,100 },  { -26,97 }, { -50,87 }, { -71,71 },
            { -87,50 }, { -97,26 }, { -100,0 }, { -97,-26 },
            { -87,-50 }, { -71,-71 }, { -50,-87 }, { -26,-97 },
        };
        int dots = p->value * 96 / 100;
        for (int i = 0; i < dots; i++) {
            int seg = i / 4;
            int t = (i % 4) * 25;
            int ax1 = dir[seg][0], ay1 = dir[seg][1];
            int ax2 = dir[(seg + 1) % 24][0];
            int ay2 = dir[(seg + 1) % 24][1];
            int vx = (ax1 * (100 - t) + ax2 * t) / 100;
            int vy = (ay1 * (100 - t) + ay2 * t) / 100;
            mui_draw_circle(s, cx + vx * (r - 2) / 100,
                            cy + vy * (r - 2) / 100, 2,
                            MUI3_COL_ACCENT);
        }
        char b[16];
        snprintf(b, sizeof(b), "%d%%", p->value);
        mui_text(s, cx - mui_text_width(b) / 2, cy - MUI_FONT_H / 2,
                 b, MUI3_COL_TEXT, MUI3_COL_BG);
        return;
    }
    mui_draw_rrect(s, ax, ay + (w->h - 6) / 2, w->w, 6, 3, MUI3_COL_STROKE);
    int fw = w->w * p->value / 100;
    if (fw > 0)
        mui_draw_rrect(s, ax, ay + (w->h - 6) / 2, fw, 6, 3,
                       MUI3_COL_ACCENT);
}

void mui_progress_init(struct mui_progress *p, int x, int y, int w, int h,
                       int ring) {
    memset(p, 0, sizeof(*p));
    mui_widget_init(&p->base, x, y, w, h);
    p->base.on_paint = progress_paint;
    p->ring = ring;
}

void mui_progress_set(struct mui_progress *p, int value) {
    if (value < 0) value = 0;
    if (value > 100) value = 100;
    p->value = value;
    p->base.dirty = 1;
}

/* ---------------- ComboBox ---------------- */

static int combo_list_h(struct mui_combobox *cb) {
    return cb->count * 30 + 8;
}

static void combo_layout(struct mui_combobox *cb) {
    cb->base.h = cb->closed_h + (cb->open ? combo_list_h(cb) : 0);
}

static void combo_paint(struct mui_widget *w, struct mui_surface *s,
                        int ax, int ay) {
    struct mui_combobox *cb = (struct mui_combobox *)w;
    unsigned int bg = w->hover ? MUI3_COL_CARD_HOVER : MUI3_COL_INPUT;
    unsigned int stroke = w->focused || cb->open ? MUI3_COL_ACCENT
                                                  : MUI3_COL_STROKE;
    mui_draw_rframe(s, ax, ay, w->w, cb->closed_h, MUI3_RADIUS_SM, stroke, bg);
    const char *sel = (cb->sel >= 0 && cb->sel < cb->count)
        ? cb->items[cb->sel] : "";
    mui_draw_text_clip(s, ax + 10, ay + (cb->closed_h - MUI_FONT_H) / 2,
                       w->w - 44, sel, MUI3_COL_TEXT, bg);
    mui_draw_icon(s, ax + w->w - 26, ay + (cb->closed_h - 16) / 2, 16,
                  MUI3_COL_TEXT3,
                  cb->open ? MUI_ICON_CHEVRON_UP : MUI_ICON_CHEVRON_DOWN);
    if (!cb->open) return;

    int ly = ay + cb->closed_h + 4;
    int lh = combo_list_h(cb);
    mui_draw_shadow(s, ax + 2, ly + 2, w->w - 4, lh - 4, MUI3_RADIUS_MD, 3);
    mui_draw_rframe(s, ax + 2, ly, w->w - 4, lh - 4, MUI3_RADIUS_MD,
                    MUI3_COL_STROKE, MUI3_COL_FLYOUT);
    for (int i = 0; i < cb->count; i++) {
        int iy = ly + 4 + i * 30;
        if (i == cb->sel) {
            mui_draw_rrect(s, ax + 6, iy, w->w - 12, 28, MUI3_RADIUS_SM,
                           MUI3_COL_SELECTED);
            mui_fill(s, ax + 6, iy + 7, 3, 14, MUI3_COL_SELECT_BAR);
        }
        mui_text(s, ax + 16, iy + (30 - MUI_FONT_H) / 2, cb->items[i],
                 i == cb->sel ? MUI3_COL_TEXT : MUI3_COL_TEXT2,
                 i == cb->sel ? MUI3_COL_SELECTED : MUI3_COL_FLYOUT);
    }
}

static void combo_down(struct mui_widget *w, int x, int y, int btn) {
    (void)x;
    struct mui_combobox *cb = (struct mui_combobox *)w;
    if (!(btn & 1)) return;
    if (!cb->open) {
        cb->open = 1;
        combo_layout(cb);
    } else if (y < cb->closed_h) {
        cb->open = 0;
        combo_layout(cb);
    } else {
        int idx = (y - cb->closed_h - 8) / 30;
        if (idx >= 0 && idx < cb->count) {
            cb->sel = idx;
            cb->open = 0;
            combo_layout(cb);
            if (cb->on_change) cb->on_change(cb);
        }
    }
    w->dirty = 1;
}

static void combo_key(struct mui_widget *w, int key) {
    struct mui_combobox *cb = (struct mui_combobox *)w;
    if (key == 27) { cb->open = 0; combo_layout(cb); w->dirty = 1; return; }
    if (key == 38 && cb->sel > 0) cb->sel--;
    else if (key == 40 && cb->sel + 1 < cb->count) cb->sel++;
    else if (key == 13) { cb->open = 0; combo_layout(cb); }
    else return;
    w->dirty = 1;
    if (cb->on_change) cb->on_change(cb);
}

void mui_combobox_init(struct mui_combobox *cb, int x, int y, int w) {
    memset(cb, 0, sizeof(*cb));
    mui_widget_init(&cb->base, x, y, w, MUI3_INPUT_H);
    cb->base.on_paint = combo_paint;
    cb->base.on_mouse_down = combo_down;
    cb->base.on_key = combo_key;
    cb->base.focusable = 1;
    cb->closed_h = MUI3_INPUT_H;
    cb->sel = 0;
}

void mui_combobox_add_item(struct mui_combobox *cb, const char *text) {
    if (cb->count >= 12 || !text) return;
    strncpy(cb->items[cb->count], text, sizeof(cb->items[0]) - 1);
    cb->count++;
    cb->base.dirty = 1;
}

void mui_combobox_set_sel(struct mui_combobox *cb, int sel) {
    if (sel < 0) sel = 0;
    if (sel >= cb->count) sel = cb->count ? cb->count - 1 : 0;
    cb->sel = sel;
    cb->base.dirty = 1;
}

/* ---------------- InfoBar ---------------- */

static unsigned int infobar_color(int severity) {
    switch (severity) {
    case MUI_INFO_SUCCESS: return MUI3_COL_OK;
    case MUI_INFO_WARNING: return MUI3_COL_WARN;
    case MUI_INFO_ERROR:   return MUI3_COL_ERR;
    default:               return MUI3_COL_ACCENT;
    }
}

static void infobar_paint(struct mui_widget *w, struct mui_surface *s,
                          int ax, int ay) {
    struct mui_infobar *ib = (struct mui_infobar *)w;
    if (!ib->open) return;
    unsigned int col = infobar_color(ib->severity);
    mui_draw_rframe(s, ax, ay, w->w, w->h, MUI3_RADIUS_MD,
                    MUI3_COL_STROKE, MUI3_COL_CARD);
    mui_fill(s, ax + 1, ay + 1, 3, w->h - 2, col);
    int icon = ib->severity == MUI_INFO_ERROR ? MUI_ICON_ERROR :
               ib->severity == MUI_INFO_WARNING ? MUI_ICON_WARNING :
               ib->severity == MUI_INFO_SUCCESS ? MUI_ICON_SUCCESS :
               MUI_ICON_INFO;
    mui_draw_icon(s, ax + 14, ay + (w->h - 20) / 2, 20, col, icon);
    mui_text(s, ax + 44, ay + 12, ib->title, MUI3_COL_TEXT, MUI3_COL_CARD);
    mui_draw_text_clip(s, ax + 44, ay + 32, w->w - 80, ib->message,
                       MUI3_COL_TEXT2, MUI3_COL_CARD);
    mui_draw_icon(s, ax + w->w - 28, ay + 12, 16, MUI3_COL_TEXT3,
                  MUI_ICON_CLOSE);
}

static void infobar_up(struct mui_widget *w, int x, int y, int btn) {
    (void)y;
    struct mui_infobar *ib = (struct mui_infobar *)w;
    if (!(btn & 1) || !ib->open) return;
    if (x > w->w - 36) {
        ib->open = 0;
        w->dirty = 1;
    }
}

void mui_infobar_init(struct mui_infobar *ib, int x, int y, int w, int h) {
    memset(ib, 0, sizeof(*ib));
    mui_widget_init(&ib->base, x, y, w, h);
    ib->base.on_paint = infobar_paint;
    ib->base.on_mouse_up = infobar_up;
    ib->base.focusable = 0;
    ib->open = 1;
}

void mui_infobar_set(struct mui_infobar *ib, int severity,
                     const char *title, const char *message) {
    ib->severity = severity;
    ib->open = 1;
    strncpy(ib->title, title ? title : "", sizeof(ib->title) - 1);
    strncpy(ib->message, message ? message : "", sizeof(ib->message) - 1);
    ib->base.dirty = 1;
}

/* ---------------- Expander ---------------- */

static void expander_paint(struct mui_widget *w, struct mui_surface *s,
                           int ax, int ay) {
    struct mui_expander *e = (struct mui_expander *)w;
    unsigned int hbg = w->hover ? MUI3_COL_CARD_HOVER : MUI3_COL_CARD;
    mui_draw_rframe(s, ax, ay, w->w, 40, MUI3_RADIUS_SM,
                    MUI3_COL_STROKE, hbg);
    mui_draw_icon(s, ax + 12, ay + 12, 16, MUI3_COL_TEXT2,
                  e->expanded ? MUI_ICON_CHEVRON_DOWN
                              : MUI_ICON_CHEVRON_RIGHT);
    mui_text(s, ax + 36, ay + 12, e->title, MUI3_COL_TEXT, hbg);
    if (!e->expanded) return;
    int cy = ay + 44;
    mui_draw_rframe(s, ax, cy, w->w, e->content_h, MUI3_RADIUS_SM,
                    MUI3_COL_STROKE_SOFT, MUI3_COL_LAYER);
}

static void expander_up(struct mui_widget *w, int x, int y, int btn) {
    (void)y;
    struct mui_expander *e = (struct mui_expander *)w;
    if (!(btn & 1)) return;
    e->expanded = !e->expanded;
    w->h = 40 + (e->expanded ? 44 + e->content_h : 0);
    w->dirty = 1;
    if (e->on_toggle) e->on_toggle(e);
}

void mui_expander_init(struct mui_expander *e, int x, int y, int w,
                       const char *title, int content_h) {
    memset(e, 0, sizeof(*e));
    mui_widget_init(&e->base, x, y, w, 40);
    e->base.on_paint = expander_paint;
    e->base.on_mouse_up = expander_up;
    e->base.focusable = 1;
    e->content_h = content_h;
    if (title) strncpy(e->title, title, sizeof(e->title) - 1);
}

void mui_expander_set_expanded(struct mui_expander *e, int on) {
    e->expanded = on ? 1 : 0;
    e->base.h = 40 + (e->expanded ? 44 + e->content_h : 0);
    e->base.dirty = 1;
}

/* ---------------- SettingCard ---------------- */

static void settingcard_paint(struct mui_widget *w, struct mui_surface *s,
                              int ax, int ay) {
    struct mui_settingcard *sc = (struct mui_settingcard *)w;
    mui_draw_rframe(s, ax, ay, w->w, w->h, MUI3_RADIUS_MD,
                    MUI3_COL_STROKE_SOFT,
                    w->hover ? MUI3_COL_CARD_HOVER : MUI3_COL_CARD);
    int cy = ay + w->h / 2;
    if (sc->icon) {
        mui_draw_circle(s, ax + 30, cy, 16, 0x333333);
        mui_draw_icon(s, ax + 22, cy - 8, 16, MUI3_COL_TEXT2, sc->icon);
    }
    int tx = sc->icon ? ax + 58 : ax + 16;
    mui_text(s, tx, ay + 14, sc->title, MUI3_COL_TEXT,
             w->hover ? MUI3_COL_CARD_HOVER : MUI3_COL_CARD);
    mui_draw_text_clip(s, tx, ay + 36, w->w - (tx - ax) - 24, sc->desc,
                       MUI3_COL_TEXT3, w->hover ? MUI3_COL_CARD_HOVER
                                                : MUI3_COL_CARD);
}

void mui_settingcard_init(struct mui_settingcard *sc, int x, int y, int w,
                          int h, int icon, const char *title,
                          const char *desc) {
    memset(sc, 0, sizeof(*sc));
    mui_widget_init(&sc->base, x, y, w, h);
    sc->base.on_paint = settingcard_paint;
    sc->icon = icon;
    if (title) strncpy(sc->title, title, sizeof(sc->title) - 1);
    if (desc) strncpy(sc->desc, desc, sizeof(sc->desc) - 1);
}

/* ---------------- Breadcrumb ---------------- */

static int breadcrumb_item_w(struct mui_breadcrumb *bc, int i) {
    return mui_text_width(bc->items[i]) + 24;
}

static void breadcrumb_paint(struct mui_widget *w, struct mui_surface *s,
                             int ax, int ay) {
    struct mui_breadcrumb *bc = (struct mui_breadcrumb *)w;
    int x = ax;
    for (int i = 0; i < bc->count; i++) {
        unsigned int fg = (i == bc->count - 1) ? MUI3_COL_TEXT
                                               : MUI3_COL_TEXT2;
        mui_text(s, x, ay + (w->h - MUI_FONT_H) / 2, bc->items[i], fg,
                 MUI3_COL_BG);
        x += mui_text_width(bc->items[i]);
        if (i + 1 < bc->count) {
            mui_draw_icon(s, x + 4, ay + (w->h - 16) / 2, 16,
                          MUI3_COL_TEXT3, MUI_ICON_CHEVRON_RIGHT);
            x += 24;
        }
    }
}

static void breadcrumb_up(struct mui_widget *w, int x, int y, int btn) {
    (void)y;
    struct mui_breadcrumb *bc = (struct mui_breadcrumb *)w;
    if (!(btn & 1)) return;
    int cx = 0;
    for (int i = 0; i < bc->count; i++) {
        int iw = breadcrumb_item_w(bc, i);
        if (x >= cx && x < cx + iw) {
            bc->current = i;
            w->dirty = 1;
            if (bc->on_select) bc->on_select(bc, i);
            return;
        }
        cx += iw;
    }
}

void mui_breadcrumb_init(struct mui_breadcrumb *bc, int x, int y, int w) {
    memset(bc, 0, sizeof(*bc));
    mui_widget_init(&bc->base, x, y, w, 32);
    bc->base.on_paint = breadcrumb_paint;
    bc->base.on_mouse_up = breadcrumb_up;
}

void mui_breadcrumb_add(struct mui_breadcrumb *bc, const char *text) {
    if (bc->count >= 8 || !text) return;
    strncpy(bc->items[bc->count], text, sizeof(bc->items[0]) - 1);
    bc->count++;
    bc->current = bc->count - 1;
    bc->base.dirty = 1;
}

/* ---------------- CommandBar ---------------- */

static int commandbar_item_x(struct mui_commandbar *cb, int index) {
    int x = 4;
    for (int i = 0; i < index; i++)
        x += mui_text_width(cb->labels[i]) + 40;
    return x;
}

static void commandbar_paint(struct mui_widget *w, struct mui_surface *s,
                             int ax, int ay) {
    struct mui_commandbar *cb = (struct mui_commandbar *)w;
    mui_fill(s, ax, ay, w->w, w->h, MUI3_COL_LAYER);
    mui_fill(s, ax, ay + w->h - 1, w->w, 1, MUI3_COL_DIVIDER);
    for (int i = 0; i < cb->count; i++) {
        int ix = commandbar_item_x(cb, i);
        int iw = mui_text_width(cb->labels[i]) + 32;
        if (i == cb->hover)
            mui_draw_rrect(s, ax + ix, ay + 6, iw, w->h - 12,
                           MUI3_RADIUS_SM, MUI3_COL_CARD_HOVER);
        mui_draw_icon(s, ax + ix + 8, ay + (w->h - 16) / 2, 16,
                      MUI3_COL_TEXT2, cb->icons[i]);
        mui_text(s, ax + ix + 30, ay + (w->h - MUI_FONT_H) / 2,
                 cb->labels[i], MUI3_COL_TEXT2, MUI3_COL_LAYER);
    }
}

static void commandbar_move(struct mui_widget *w, int x, int y) {
    (void)y;
    struct mui_commandbar *cb = (struct mui_commandbar *)w;
    int hover = -1;
    for (int i = 0; i < cb->count; i++) {
        int ix = commandbar_item_x(cb, i);
        int iw = mui_text_width(cb->labels[i]) + 32;
        if (x >= ix && x < ix + iw) { hover = i; break; }
    }
    if (hover != cb->hover) {
        cb->hover = hover;
        w->dirty = 1;
    }
}

static void commandbar_up(struct mui_widget *w, int x, int y, int btn) {
    (void)y;
    struct mui_commandbar *cb = (struct mui_commandbar *)w;
    if (!(btn & 1)) return;
    for (int i = 0; i < cb->count; i++) {
        int ix = commandbar_item_x(cb, i);
        int iw = mui_text_width(cb->labels[i]) + 32;
        if (x >= ix && x < ix + iw) {
            if (cb->on_command) cb->on_command(cb, i);
            return;
        }
    }
}

void mui_commandbar_init(struct mui_commandbar *cb, int x, int y, int w,
                         int h) {
    memset(cb, 0, sizeof(*cb));
    mui_widget_init(&cb->base, x, y, w, h);
    cb->base.on_paint = commandbar_paint;
    cb->base.on_mouse_move = commandbar_move;
    cb->base.on_mouse_up = commandbar_up;
    cb->hover = -1;
}

void mui_commandbar_add(struct mui_commandbar *cb, int icon,
                        const char *label) {
    if (cb->count >= 6 || !label) return;
    cb->icons[cb->count] = icon;
    strncpy(cb->labels[cb->count], label, sizeof(cb->labels[0]) - 1);
    cb->count++;
    cb->base.dirty = 1;
}
