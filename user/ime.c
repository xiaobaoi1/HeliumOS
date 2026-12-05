#include "ime.h"
#include "syscall.h"
#include "stdio.h"
#include "string.h"
#include "wm_proto.h"

#define IME_PAGE_SIZE 9

void ime_init(struct ime_ctx *ctx) {
    ctx->active = 0;
    ctx->pinyin_len = 0;
    ctx->pinyin[0] = '\0';
    ctx->show_hint = 0;
    ctx->page = 0;
    ctx->sel = 0;
}

static void ime_reset_compose(struct ime_ctx *ctx) {
    ctx->pinyin_len = 0;
    ctx->pinyin[0] = '\0';
    ctx->show_hint = 0;
    ctx->page = 0;
    ctx->sel = 0;
}

/* 取当前页的第一个候选在全部匹配记录中的下标 */
static int ime_page_base(const struct ime_ctx *ctx) {
    return ctx->page * IME_PAGE_SIZE;
}

static int ime_page_lookup(const struct ime_ctx *ctx,
                           struct ime_candidate *out, int max) {
    return ime_lookup_prefix(ctx->pinyin, out, max, ime_page_base(ctx));
}

/* 构建候选词提示。显示当前页全部候选（最多 9 个），
 * 并在头部显示选中候选的自动补全拼音。 */
static void ime_format_hint(struct ime_ctx *ctx, char *out, int size) {
    if (!ctx->show_hint || !ctx->active) {
        out[0] = '\0';
        return;
    }

    if (ctx->pinyin_len == 0) {
        snprintf(out, size, "IME: 拼音输入");
        return;
    }

    struct ime_candidate cands[IME_PAGE_SIZE];
    int cnt = ime_page_lookup(ctx, cands, IME_PAGE_SIZE);

    /* 翻页越界（例如删除拼音后页码残留）：回退到有内容的页。 */
    while (cnt == 0 && ctx->page > 0) {
        ctx->page--;
        ctx->sel = 0;
        cnt = ime_page_lookup(ctx, cands, IME_PAGE_SIZE);
    }

    if (cnt == 0) {
        snprintf(out, size, "IME: %s", ctx->pinyin);
        return;
    }

    if (ctx->sel >= cnt) ctx->sel = cnt - 1;
    if (ctx->sel < 0) ctx->sel = 0;

    int n = snprintf(out, size, "IME: %s->%.*s", ctx->pinyin,
                     (int)cands[ctx->sel].pinyin_len, cands[ctx->sel].pinyin);
    for (int i = 0; i < cnt; i++) {
        if (n >= size - 1) break;
        n += snprintf(out + n, size - n, " %s%d:%.*s",
                      i == ctx->sel ? ">" : "",
                      i + 1,
                      (int)cands[i].word_len, cands[i].word);
    }

    /* 下一页还有词时给出提示 */
    if (n < size - 1) {
        struct ime_candidate next;
        if (ime_lookup_prefix(ctx->pinyin, &next, 1,
                              (ctx->page + 1) * IME_PAGE_SIZE) > 0)
            snprintf(out + n, size - n, " =");
    }
}

const char* ime_get_hint(struct ime_ctx *ctx) {
    static char hint_buf[192];
    ime_format_hint(ctx, hint_buf, sizeof(hint_buf));
    return hint_buf;
}

/* 受保护的安全插入，防止 MUI 内部对多字节字符越界处理导致崩溃 */
static void safe_textbox_insert(struct mui_textbox *tb, const char *s) {
    if (!tb || !s) return;
    int slen = strlen(s);
    if (slen == 0) return;

    /* 防止长度溢出，假设 MUI 文本框最大长度宏定义在头文件中 */
    if (tb->len + slen >= MUI_TEXTBOX_MAX_LEN) return;

    int tail = tb->len - tb->cursor;
    if (tail > 0) {
        memmove(tb->text + tb->cursor + slen, tb->text + tb->cursor, tail);
    }
    memcpy(tb->text + tb->cursor, s, slen);
    tb->len += slen;
    tb->cursor += slen;
    tb->text[tb->len] = '\0';
    tb->base.dirty = 1;
}

/* 提交第 pick 个候选（pick 为全部匹配记录中的下标） */
static int ime_commit_index(struct ime_ctx *ctx, int pick,
                            struct mui_textbox *target,
                            ime_commit_cb commit_cb, void *userdata) {
    struct ime_candidate cand;
    if (pick < 0) return 0;
    if (ime_lookup_prefix(ctx->pinyin, &cand, 1, pick) <= 0) return 0;

    char word[64];
    unsigned int wl = cand.word_len;
    if (wl > sizeof(word) - 1) wl = sizeof(word) - 1;
    memcpy(word, cand.word, wl);
    word[wl] = '\0';

    if (target) safe_textbox_insert(target, word);
    if (commit_cb) commit_cb(word, userdata);
    ime_reset_compose(ctx);
    return 1;
}

/* 当前页候选数量（用于选择边界） */
static int ime_page_count(struct ime_ctx *ctx) {
    struct ime_candidate cands[IME_PAGE_SIZE];
    return ime_page_lookup(ctx, cands, IME_PAGE_SIZE);
}

int ime_process_key(struct ime_ctx *ctx, int key, unsigned int mods, 
                    struct mui_textbox *target, 
                    ime_commit_cb commit_cb, void *userdata) {
    if (key == ' ' && (mods & WM_MOD_CTRL)) {
        if (!target && !commit_cb) return 0;
        ctx->active = !ctx->active;
        ime_reset_compose(ctx);
        ctx->show_hint = ctx->active;
        return 1;
    }

    if (!ctx->active) return 0;

    /* 字母键转为小写进入拼音缓冲；新输入回到第一页/第一个候选。 */
    if (key >= 'A' && key <= 'Z') key = key - 'A' + 'a';
    if (key >= 'a' && key <= 'z') {
        if (ctx->pinyin_len < (int)sizeof(ctx->pinyin) - 1) {
            ctx->pinyin[ctx->pinyin_len++] = (char)key;
            ctx->pinyin[ctx->pinyin_len] = '\0';
        }
        ctx->show_hint = 1;
        ctx->page = 0;
        ctx->sel = 0;
        return 1;
    }

    /* 退格删拼音，如果没拼音了不拦截，交由文本框处理 */
    if (key == '\b' || key == 127) {
        if (ctx->pinyin_len == 0) return 0;
        ctx->pinyin[--ctx->pinyin_len] = '\0';
        ctx->show_hint = 1;
        ctx->page = 0;
        ctx->sel = 0;
        return 1;
    }

    /* 空格或回车：上屏当前选中词 */
    if (key == ' ' || key == '\r' || key == '\n') {
        if (ctx->pinyin_len == 0) return 0;
        ime_commit_index(ctx, ime_page_base(ctx) + ctx->sel,
                         target, commit_cb, userdata);
        return 1;
    }

    /* 数字键选词：当前页第 1-9 个 */
    if (key >= '1' && key <= '9') {
        if (ctx->pinyin_len == 0) return 0;
        ime_commit_index(ctx, ime_page_base(ctx) + (key - '1'),
                         target, commit_cb, userdata);
        return 1;
    }

    /* '[' / ']' 在当前页内移动选中项 */
    if (key == '[' || key == ']') {
        if (ctx->pinyin_len == 0) return 0;
        int cnt = ime_page_count(ctx);
        if (cnt <= 0) return 1;
        if (key == '[') ctx->sel--;
        else            ctx->sel++;
        if (ctx->sel < 0) ctx->sel = 0;
        if (ctx->sel >= cnt) ctx->sel = cnt - 1;
        return 1;
    }

    /* '-' / '=' 翻页；同时兼容 ',' / '.' 和 TERM 的 PageUp/PageDown。 */
    if (key == '-' || key == ',' || key == IME_KEY_PAGE_UP ||
        key == '=' || key == '.' || key == IME_KEY_PAGE_DOWN) {
        if (ctx->pinyin_len == 0) return 0;
        if (key == '-' || key == ',' || key == IME_KEY_PAGE_UP) {
            if (ctx->page > 0) {
                ctx->page--;
                ctx->sel = 0;
            }
        } else {
            struct ime_candidate next;
            if (ime_lookup_prefix(ctx->pinyin, &next, 1,
                                  (ctx->page + 1) * IME_PAGE_SIZE) > 0) {
                ctx->page++;
                ctx->sel = 0;
            }
        }
        return 1;
    }

    if (key == 27) {
        if (!ctx->pinyin_len && !ctx->show_hint) return 0;
        ime_reset_compose(ctx);
        return 1;
    }

    return 0;
}
