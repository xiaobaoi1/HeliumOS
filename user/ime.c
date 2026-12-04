#include "ime.h"
#include "syscall.h"
#include "stdio.h"
#include "string.h"
#include "wm_proto.h"

void ime_init(struct ime_ctx *ctx) {
    ctx->active = 0;
    ctx->pinyin_len = 0;
    ctx->pinyin[0] = '\0';
    ctx->show_hint = 0;
    ctx->page = 0;
}

/* 取候选列表（'\0' 分隔）中第 n 个候选 */
static const char *cand_nth(char *buf, int n) {
    while (n-- > 0) {
        while (*buf) buf++;
        buf++;
        if (!*buf) return NULL;
    }
    return buf[0] ? buf : NULL;
}

/* 构建候选词提示（利用外部传入的 buf，避免使用静态全局变量） */
static void ime_format_hint(struct ime_ctx *ctx, char *out, int size) {
    if (!ctx->show_hint || !ctx->active) {
        out[0] = '\0';
        return;
    }
    
    if (ctx->pinyin_len == 0) {
        snprintf(out, size, "IME: 拼音输入");
        return;
    }

    char cands[4096];
    int cnt = ime_lookup_pinyin(ctx->pinyin, cands, sizeof(cands),
                                IME_CAND_MAX);
    if (cnt == 0 && ime_dict_count() == 0) {
        snprintf(out, size, "IME: 词库不可用");
        return;
    }

    int pages = (cnt + IME_PAGE_SIZE - 1) / IME_PAGE_SIZE;
    if (pages <= 0) pages = 1;
    if (ctx->page < 0) ctx->page = 0;
    if (ctx->page >= pages) ctx->page = pages - 1;

    int start = ctx->page * IME_PAGE_SIZE;
    int n = snprintf(out, size, "IME: %s", ctx->pinyin);
    int show = cnt - start;
    if (show > IME_PAGE_SIZE) show = IME_PAGE_SIZE;
    for (int i = 0; i < show; i++) {
        const char *w = cand_nth(cands, start + i);
        if (!w) break;
        if (n >= size - 1) break;
        n += snprintf(out + n, size - n, " %d:%s", i + 1, w);
    }
    if (pages > 1 && n < size - 1)
        snprintf(out + n, size - n, " [%d/%d]", ctx->page + 1, pages);
}

const char* ime_get_hint(struct ime_ctx *ctx) {
    static char hint_buf[256];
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

/* 提交第 pick 个候选（pick 从 0 开始） */
static int ime_commit(struct ime_ctx *ctx, int pick,
                      struct mui_textbox *target,
                      ime_commit_cb commit_cb, void *userdata) {
    char cands[4096];
    int cnt = ime_lookup_pinyin(ctx->pinyin, cands, sizeof(cands),
                                IME_CAND_MAX);
    if (pick < 0 || pick >= cnt) return 0;
    const char *w = cand_nth(cands, pick);
    if (!w) return 0;
    if (target) safe_textbox_insert(target, w);
    if (commit_cb) commit_cb(w, userdata);
    ctx->pinyin_len = 0;
    ctx->pinyin[0] = '\0';
    ctx->show_hint = 0;
    ctx->page = 0;
    return 1;
}

/* 翻页；返回 1 表示按键被 IME 消费。 */
static int ime_page(struct ime_ctx *ctx, int delta) {
    char cands[4096];
    int cnt = ime_lookup_pinyin(ctx->pinyin, cands, sizeof(cands),
                                IME_CAND_MAX);
    if (cnt <= 0) return 1;

    int pages = (cnt + IME_PAGE_SIZE - 1) / IME_PAGE_SIZE;
    if (pages < 1) pages = 1;
    int page = ctx->page + delta;
    if (page < 0) page = 0;
    if (page >= pages) page = pages - 1;
    ctx->page = page;
    ctx->show_hint = 1;
    return 1;
}

int ime_process_key(struct ime_ctx *ctx, int key, unsigned int mods, 
                    struct mui_textbox *target, 
                    ime_commit_cb commit_cb, void *userdata) {
    if (key == ' ' && (mods & WM_MOD_CTRL)) {
        if (!target && !commit_cb) return 0;
        ctx->active = !ctx->active;
        ctx->pinyin_len = 0;
        ctx->pinyin[0] = '\0';
        ctx->show_hint = ctx->active;
        ctx->page = 0;
        return 1;
    }

    if (!ctx->active) return 0;

    /* 字母键转为小写进入拼音缓冲 */
    if (key >= 'A' && key <= 'Z') key = key - 'A' + 'a';
    if (key >= 'a' && key <= 'z') {
        if (ctx->pinyin_len < (int)sizeof(ctx->pinyin) - 1) {
            ctx->pinyin[ctx->pinyin_len++] = (char)key;
            ctx->pinyin[ctx->pinyin_len] = '\0';
        }
        ctx->show_hint = 1;
        ctx->page = 0;
        return 1;
    }

    /* 退格删拼音，如果没拼音了不拦截，交由文本框处理 */
    if (key == '\b' || key == 127) {
        if (ctx->pinyin_len == 0) return 0;
        ctx->pinyin[--ctx->pinyin_len] = '\0';
        ctx->show_hint = 1;
        ctx->page = 0;
        return 1;
    }

    /* 翻页：英文逗号/句号，兼用减号/等号；PageUp/PageDown 由 TERM 转换。 */
    if (key == ',' || key == '-' || key == IME_KEY_PAGE_UP) {
        if (ctx->pinyin_len == 0) return 0;
        return ime_page(ctx, -1);
    }
    if (key == '.' || key == '=' || key == IME_KEY_PAGE_DOWN) {
        if (ctx->pinyin_len == 0) return 0;
        return ime_page(ctx, 1);
    }

    /* 空格或回车：上屏当前页首选词 */
    if (key == ' ' || key == '\r' || key == '\n') {
        if (ctx->pinyin_len == 0) return 0;
        ime_commit(ctx, ctx->page * IME_PAGE_SIZE,
                   target, commit_cb, userdata);
        return 1;
    }

    /* 数字键选当前页的词 */
    if (key >= '1' && key <= '9') {
        if (ctx->pinyin_len == 0) return 0;
        ime_commit(ctx, ctx->page * IME_PAGE_SIZE + (key - '1'),
                   target, commit_cb, userdata);
        return 1;
    }

    if (key == 27) {
        if (!ctx->pinyin_len && !ctx->show_hint) return 0;
        ctx->pinyin_len = 0;
        ctx->pinyin[0] = '\0';
        ctx->show_hint = 0;
        ctx->page = 0;
        return 1;
    }

    return 0;
}
