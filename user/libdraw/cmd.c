/* libdraw/cmd.c —— 绘制命令列表：客户端记录 + WM 执行。 */
#include "libdraw/cmd.h"
#include "string.h"

/* ---------------- 客户端 ---------------- */

void draw_cmd_init(struct draw_cmd_list *list) {
    if (!list) return;
    memset(list, 0, sizeof(*list));
    list->magic = DRAW_CMD_MAGIC;
    list->version = DRAW_CMD_VERSION;
}

void draw_cmd_reset(struct draw_cmd_list *list) {
    if (!list) return;
    list->count = 0;
    list->version = DRAW_CMD_VERSION;
    list->magic = DRAW_CMD_MAGIC;
}

static struct draw_cmd *cmd_push(struct draw_cmd_list *list, uint32_t type) {
    if (!list || list->count >= DRAW_CMD_MAX) return NULL;
    struct draw_cmd *c = &list->cmds[list->count++];
    memset(c, 0, sizeof(*c));
    c->type = type;
    return c;
}

void draw_cmd_fill(struct draw_cmd_list *list, int x, int y, int w, int h,
                   uint32_t argb) {
    struct draw_cmd *c = cmd_push(list, DRAW_CMD_FILL);
    if (!c) return;
    c->x = x; c->y = y; c->w = w; c->h = h; c->argb = argb;
}

void draw_cmd_text(struct draw_cmd_list *list, int x, int y, const char *utf8,
                   uint32_t argb, uint32_t bg) {
    struct draw_cmd *c = cmd_push(list, DRAW_CMD_TEXT);
    if (!c) return;
    c->x = x; c->y = y; c->argb = argb; c->bg = bg;
    int n = 0;
    const char *p = utf8 ? utf8 : "";
    while (*p && n < (int)sizeof(c->text) - 1) c->text[n++] = *p++;
    c->text[n] = '\0';
}

void draw_cmd_glyph(struct draw_cmd_list *list, const struct glyph_key *key,
                    int x, int y, uint32_t argb) {
    struct draw_cmd *c = cmd_push(list, DRAW_CMD_GLYPH);
    if (!c) return;
    c->key = *key;
    c->x = x; c->y = y; c->argb = argb;
}

void draw_cmd_submit(struct draw_cmd_list *list) {
    if (!list) return;
    if (list->magic != DRAW_CMD_MAGIC) draw_cmd_init(list);
    if (list->count < DRAW_CMD_MAX) {
        struct draw_cmd *c = &list->cmds[list->count];
        memset(c, 0, sizeof(*c));
        c->type = DRAW_CMD_END;
        list->count++;
    }
    list->seq++;
}

/* ---------------- 执行端 ---------------- */

int draw_cmd_execute(const struct draw_cmd_list *list, struct draw_target *t,
                     int ox, int oy) {
    if (!list || !t) return -1;
    if (list->magic != DRAW_CMD_MAGIC || list->version != DRAW_CMD_VERSION)
        return -1;

    int done = 0;
    uint32_t n = list->count;
    if (n > DRAW_CMD_MAX) n = DRAW_CMD_MAX;

    for (uint32_t i = 0; i < n; i++) {
        const struct draw_cmd *c = &list->cmds[i];
        if (c->type == DRAW_CMD_END) break;

        if (c->type == DRAW_CMD_FILL) {
            draw_fill_rect(t, ox + c->x, oy + c->y, c->w, c->h, c->argb);
        } else if (c->type == DRAW_CMD_TEXT) {
            draw_text_cells(t, ox + c->x, oy + c->y, c->text, c->argb, c->bg,
                            c->bg ? 1 : 0);
        } else if (c->type == DRAW_CMD_GLYPH) {
            struct text_glyph g;
            struct glyph_key k = c->key;
            if (text_glyph(&k, &g) == 0)
                draw_cell_glyph(t, ox + c->x, oy + c->y, g.w, g.h, g.cov,
                                g.stride, c->argb, 255);
        }
        done++;
    }
    return done;
}
