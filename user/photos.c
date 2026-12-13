#include "syscall.h"
#include "stdio.h"
#include "string.h"
#include "stdlib.h"
#include <stdint.h>
#include "wm_proto.h"
#include "shm_layout.h"
#include "image.h"
#include "wm_font.h"
#include "unicode_font.h"
#include "desktop_gfx.h"

#define PHOTO_TOOLBAR_H  44
#define PHOTO_STATUS_H   26
#define PHOTO_MIN_W      700
#define PHOTO_MIN_H      360

#define PHOTO_COL_BG      0x15171C
#define PHOTO_COL_CANVAS  0x0B0D11
#define PHOTO_COL_PANEL   0x1D2027
#define PHOTO_COL_BTN     0x282C35
#define PHOTO_COL_HOVER   0x353C48
#define PHOTO_COL_BORDER  0x343842
#define PHOTO_COL_TEXT    0xF0F2F5
#define PHOTO_COL_DIM     0x9AA3AF
#define PHOTO_COL_ACCENT  0x4CC2FF

enum {
    ACT_ZOOM_OUT = 0,
    ACT_ZOOM_IN,
    ACT_FIT,
    ACT_ACTUAL,
    ACT_ROT_L,
    ACT_ROT_R,
    ACT_FLIP_H,
    ACT_FLIP_V,
    ACT_GRAY,
    ACT_UNDO,
    ACT_SAVE,
    ACT_COUNT
};

struct photo_button {
    int x, w;
    const char *label;
};

static unsigned int *g_pixels;
static struct shm_hdr *g_hdr;
static char g_shm_name[20], g_ev_name[28];
static int g_shm_gen;
static int g_ev = -1, g_inbox = -1;
static int g_cw = 900, g_ch = 620, g_map_size;

static struct image_anim g_anim;
static int g_anim_ok;
static int g_frame;
static int g_next_ms;
static int g_elapsed;

/* 编辑后的当前图像；未编辑时直接使用 g_anim 当前帧。 */
static struct image g_edit;
static struct image g_undo;
static int g_edited;
static int g_saved = 1;
static char g_path[160];
static char g_message[96];

static int g_fit = 1;
static float g_scale = 1.0f;
static int g_pan_x, g_pan_y;
static int g_dragging;
static int g_drag_last_x, g_drag_last_y;
static int g_hover_action = -1;
static struct photo_button g_buttons[ACT_COUNT];

static void render_frame(int idx);

static void publish_all(void) {
    if (!g_hdr) return;
    g_hdr->pub_x0 = 0; g_hdr->pub_y0 = 0;
    g_hdr->pub_x1 = (uint32_t)g_cw; g_hdr->pub_y1 = (uint32_t)g_ch;
    g_hdr->counter++;
    g_hdr->cur_x0 = SHM_DIRTY_EMPTY; g_hdr->cur_y0 = 0;
    g_hdr->cur_x1 = 0; g_hdr->cur_y1 = 0;
}

static int create_window(const char *title) {
    g_map_size = shm_total_size(g_cw, g_ch);
    int shm_id = sys_shm_open(g_shm_name, g_map_size, 0);
    if (shm_id < 0) return -1;
    unsigned int addr = sys_mmap(0, g_map_size, PROT_READ | PROT_WRITE,
                             MAP_SHARED, shm_id, 0);
    if ((int)addr <= 0) return -1;
    g_hdr = (struct shm_hdr*)addr;
    g_pixels = (unsigned int*)(addr + SHM_HDR_SIZE);
    memset(g_pixels, 0, (size_t)g_cw * g_ch * 4);
    g_hdr->counter = 0;
    g_hdr->cur_x0 = SHM_DIRTY_EMPTY; g_hdr->cur_y0 = 0;
    g_hdr->cur_x1 = 0; g_hdr->cur_y1 = 0;
    g_hdr->pub_x0 = SHM_DIRTY_EMPTY; g_hdr->pub_y0 = 0;
    g_hdr->pub_x1 = 0; g_hdr->pub_y1 = 0;

    pipe_unlink(g_ev_name);
    int fds[2];
    if (pipe_named(g_ev_name, fds) < 0) return -1;
    g_ev = fds[0]; pipe_close(fds[1]);

    struct wm_request req;
    memset(&req, 0, sizeof(req));
    req.magic = WM_MAGIC; req.type = WM_REQ_CREATE; req.kind = WM_KIND_NORMAL;
    req.x = 80; req.y = 50; req.w = g_cw; req.h = g_ch;
    req.min_w = PHOTO_MIN_W; req.min_h = PHOTO_MIN_H;
    req.max_w = 0; req.max_h = 0;
    req.owner_pid = proc_getpid();
    strncpy(req.shm_name, g_shm_name, sizeof(req.shm_name) - 1);
    strncpy(req.ev_name, g_ev_name, sizeof(req.ev_name) - 1);
    strncpy(req.title, title, sizeof(req.title) - 1);
    if (pipe_write(g_inbox, &req, sizeof(req)) != sizeof(req)) return -1;
    return 0;
}

static int text_width(const char *s) {
    int w = 0;
    const unsigned char *p = (const unsigned char*)s;
    while (*p) {
        uint32_t cp;
        int n = ufont_utf8_decode(p, &cp);
        int cw = wm_font_width((int)cp);
        w += cw ? cw : 8;
        p += n;
    }
    return w;
}

static void draw_text(int x, int y, const char *s,
                      unsigned int fg, unsigned int bg) {
    gfx_draw_text(g_pixels, g_cw, g_ch, x, y, s, fg, bg);
}

static void fill_rect(int x, int y, int w, int h, unsigned int c) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > g_cw) w = g_cw - x;
    if (y + h > g_ch) h = g_ch - y;
    if (w <= 0 || h <= 0) return;
    for (int j = 0; j < h; j++) {
        unsigned int *d = g_pixels + (size_t)(y + j) * g_cw + x;
        for (int i = 0; i < w; i++) d[i] = c;
    }
}

static const char *button_label(int act) {
    static const char *labels[ACT_COUNT] = {
        "-", "+", "Fit", "1:1", "Rot L", "Rot R",
        "Flip H", "Flip V", "Gray", "Undo", "Save BMP"
    };
    return (act >= 0 && act < ACT_COUNT) ? labels[act] : "";
}

static int button_enabled(int act) {
    if (act == ACT_UNDO) return g_undo.pixels != NULL;
    if (act == ACT_SAVE) return g_edited && !g_saved;
    if (act == ACT_GRAY || act == ACT_ROT_L || act == ACT_ROT_R ||
        act == ACT_FLIP_H || act == ACT_FLIP_V)
        return g_anim_ok || g_edit.pixels;
    return 1;
}

static void layout_buttons(void) {
    int x = 12;
    for (int i = 0; i < ACT_COUNT; i++) {
        int tw = text_width(button_label(i));
        int w = tw + 18;
        if (w < 30) w = 30;
        g_buttons[i].x = x;
        g_buttons[i].w = w;
        x += w + 6;
    }
}

static int button_at(int x, int y) {
    if (y < 7 || y >= 37) return -1;
    for (int i = 0; i < ACT_COUNT; i++) {
        if (x >= g_buttons[i].x && x < g_buttons[i].x + g_buttons[i].w)
            return i;
    }
    return -1;
}

static void paint_chrome(void) {
    fill_rect(0, 0, g_cw, PHOTO_TOOLBAR_H, PHOTO_COL_PANEL);
    fill_rect(0, PHOTO_TOOLBAR_H - 1, g_cw, 1, PHOTO_COL_BORDER);

    for (int i = 0; i < ACT_COUNT; i++) {
        struct photo_button *b = &g_buttons[i];
        int enabled = button_enabled(i);
        unsigned int bg = (g_hover_action == i && enabled)
                       ? PHOTO_COL_HOVER : PHOTO_COL_BTN;
        if (i == ACT_SAVE && enabled) bg = 0x23506A;
        fill_rect(b->x, 7, b->w, 29, bg);
        fill_rect(b->x, 7, b->w, 1, PHOTO_COL_BORDER);
        unsigned int fg = enabled ? PHOTO_COL_TEXT : 0x626A75;
        int tw = text_width(button_label(i));
        draw_text(b->x + (b->w - tw) / 2, 13, button_label(i), fg, bg);
    }

    int sy = g_ch - PHOTO_STATUS_H;
    fill_rect(0, sy, g_cw, PHOTO_STATUS_H, PHOTO_COL_PANEL);
    fill_rect(0, sy, g_cw, 1, PHOTO_COL_BORDER);
}

static int image_size(int *iw, int *ih) {
    if (g_edit.pixels) {
        *iw = g_edit.w; *ih = g_edit.h;
        return 1;
    }
    if (g_anim_ok && g_frame >= 0 && g_frame < g_anim.count) {
        *iw = g_anim.w; *ih = g_anim.h;
        return g_anim.frames[g_frame].pixels != NULL;
    }
    *iw = 0; *ih = 0;
    return 0;
}

static uint32_t *image_pixels(void) {
    if (g_edit.pixels) return g_edit.pixels;
    if (g_anim_ok && g_frame >= 0 && g_frame < g_anim.count)
        return g_anim.frames[g_frame].pixels;
    return NULL;
}

static float fit_scale_for(int iw, int ih, int vh) {
    float fit = (float)g_cw / (float)iw;
    float fy = (float)vh / (float)ih;
    return fy < fit ? fy : fit;
}

static void clamp_pan(int dw, int dh) {
    int vw = g_cw;
    int vh = g_ch - PHOTO_TOOLBAR_H - PHOTO_STATUS_H;
    int max_x = dw > vw ? (dw - vw + 1) / 2 : 0;
    int max_y = dh > vh ? (dh - vh + 1) / 2 : 0;
    if (g_pan_x > max_x) g_pan_x = max_x;
    if (g_pan_x < -max_x) g_pan_x = -max_x;
    if (g_pan_y > max_y) g_pan_y = max_y;
    if (g_pan_y < -max_y) g_pan_y = -max_y;
}

static void render_frame(int idx) {
    fill_rect(0, 0, g_cw, g_ch, PHOTO_COL_CANVAS);
    layout_buttons();
    paint_chrome();
    fill_rect(0, PHOTO_TOOLBAR_H, g_cw,
              g_ch - PHOTO_TOOLBAR_H - PHOTO_STATUS_H, PHOTO_COL_CANVAS);

    int iw, ih;
    uint32_t *src = image_size(&iw, &ih) ? image_pixels() : NULL;
    if (src && iw > 0 && ih > 0) {
        int vh = g_ch - PHOTO_TOOLBAR_H - PHOTO_STATUS_H;
        float fit = fit_scale_for(iw, ih, vh);
        float scale = g_fit ? fit : g_scale;
        if (scale < 0.02f) scale = 0.02f;
        if (scale > 32.0f) scale = 32.0f;

        int dw = (int)(iw * scale);
        int dh = (int)(ih * scale);
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
        if (g_fit) { g_pan_x = 0; g_pan_y = 0; }
        clamp_pan(dw, dh);

        int dx = (g_cw - dw) / 2 + g_pan_x;
        int dy = PHOTO_TOOLBAR_H + (vh - dh) / 2 + g_pan_y;
        int x0 = dx < 0 ? 0 : dx;
        int y0 = dy < PHOTO_TOOLBAR_H ? PHOTO_TOOLBAR_H : dy;
        int x1 = dx + dw > g_cw ? g_cw : dx + dw;
        int y1 = dy + dh > PHOTO_TOOLBAR_H + vh
               ? PHOTO_TOOLBAR_H + vh : dy + dh;

        for (int y = y0; y < y1; y++) {
            int sy = (y - dy) * ih / dh;
            if (sy < 0) sy = 0;
            if (sy >= ih) sy = ih - 1;
            unsigned int *dst = g_pixels + (size_t)y * g_cw;
            for (int x = x0; x < x1; x++) {
                int sx = (x - dx) * iw / dw;
                if (sx < 0) sx = 0;
                if (sx >= iw) sx = iw - 1;
                unsigned int c = src[(size_t)sy * iw + sx];
                if ((c >> 24) == 0) continue;
                dst[x] = c & 0xFFFFFFu;
            }
        }

        char info[96];
        int percent = (int)(scale * 100.0f + 0.5f);
        snprintf(info, sizeof(info), "%d x %d    %d%%", iw, ih, percent);
        draw_text(14, g_ch - PHOTO_STATUS_H + 5, info,
                  PHOTO_COL_DIM, PHOTO_COL_PANEL);
    } else {
        const char *msg = "No image data";
        int tw = text_width(msg);
        draw_text((g_cw - tw) / 2, g_ch / 2, msg,
                  PHOTO_COL_DIM, PHOTO_COL_CANVAS);
    }

    if (g_message[0]) {
        int tw = text_width(g_message);
        int x = g_cw - tw - 14;
        if (x < 220) x = 220;
        draw_text(x, g_ch - PHOTO_STATUS_H + 5, g_message,
                  PHOTO_COL_TEXT, PHOTO_COL_PANEL);
    } else if (g_edited) {
        const char *msg = g_saved ? "Saved" : "Edited - Save BMP or Ctrl+S";
        int tw = text_width(msg);
        int x = g_cw - tw - 14;
        draw_text(x, g_ch - PHOTO_STATUS_H + 5, msg,
                  g_saved ? PHOTO_COL_DIM : PHOTO_COL_ACCENT,
                  PHOTO_COL_PANEL);
    }

    publish_all();
}

static void set_message(const char *msg) {
    strncpy(g_message, msg ? msg : "", sizeof(g_message) - 1);
    g_message[sizeof(g_message) - 1] = '\0';
}

static void zoom_by(float factor) {
    int iw, ih;
    if (!image_size(&iw, &ih)) return;
    int vh = g_ch - PHOTO_TOOLBAR_H - PHOTO_STATUS_H;
    float fit = fit_scale_for(iw, ih, vh);
    float cur = g_fit ? fit : g_scale;
    cur *= factor;
    if (cur < 0.05f) cur = 0.05f;
    if (cur > 16.0f) cur = 16.0f;
    g_fit = 0;
    g_scale = cur;
    g_message[0] = '\0';
    render_frame(g_frame);
}

static void zoom_fit(void) {
    g_fit = 1;
    g_pan_x = g_pan_y = 0;
    g_message[0] = '\0';
    render_frame(g_frame);
}

static void zoom_actual(void) {
    g_fit = 0;
    g_scale = 1.0f;
    g_pan_x = g_pan_y = 0;
    g_message[0] = '\0';
    render_frame(g_frame);
}

static int ensure_editable(void) {
    if (g_edit.pixels) return 1;
    int iw, ih;
    uint32_t *src = image_size(&iw, &ih) ? image_pixels() : NULL;
    if (!src || iw <= 0 || ih <= 0) return 0;
    size_t bytes = (size_t)iw * ih * 4;
    uint32_t *dst = (uint32_t*)malloc(bytes);
    if (!dst) { set_message("Not enough memory"); return 0; }
    memcpy(dst, src, bytes);
    g_edit.w = iw; g_edit.h = ih; g_edit.pixels = dst;
    g_edited = 1;
    return 1;
}

static void remember_undo(void) {
    free(g_undo.pixels);
    g_undo.pixels = NULL;
    g_undo.w = 0; g_undo.h = 0;
    size_t bytes = (size_t)g_edit.w * g_edit.h * 4;
    uint32_t *dst = (uint32_t*)malloc(bytes);
    if (!dst) return;
    memcpy(dst, g_edit.pixels, bytes);
    g_undo.w = g_edit.w;
    g_undo.h = g_edit.h;
    g_undo.pixels = dst;
}

static void apply_transform(int act) {
    if (!ensure_editable()) return;
    remember_undo();

    int iw = g_edit.w, ih = g_edit.h;
    int nw = iw, nh = ih;
    if (act == ACT_ROT_L || act == ACT_ROT_R) { nw = ih; nh = iw; }

    uint32_t *dst = (uint32_t*)malloc((size_t)nw * nh * 4);
    if (!dst) { set_message("Not enough memory"); return; }

    for (int y = 0; y < ih; y++) {
        for (int x = 0; x < iw; x++) {
            uint32_t c = g_edit.pixels[(size_t)y * iw + x];
            int dx = x, dy = y;
            if (act == ACT_ROT_R) {
                dx = ih - 1 - y; dy = x;
            } else if (act == ACT_ROT_L) {
                dx = y; dy = iw - 1 - x;
            } else if (act == ACT_FLIP_H) {
                dx = iw - 1 - x;
            } else if (act == ACT_FLIP_V) {
                dy = ih - 1 - y;
            } else if (act == ACT_GRAY) {
                int r = (c >> 16) & 0xFF;
                int g = (c >> 8) & 0xFF;
                int b = c & 0xFF;
                int l = (r * 30 + g * 59 + b * 11) / 100;
                c = (c & 0xFF000000u) | (uint32_t)((l << 16) | (l << 8) | l);
            }
            dst[(size_t)dy * nw + dx] = c;
        }
    }

    free(g_edit.pixels);
    g_edit.pixels = dst;
    g_edit.w = nw;
    g_edit.h = nh;
    g_saved = 0;
    g_message[0] = '\0';
    render_frame(g_frame);
}

static void undo_edit(void) {
    if (!g_undo.pixels) return;
    free(g_edit.pixels);
    g_edit.pixels = g_undo.pixels;
    g_edit.w = g_undo.w;
    g_edit.h = g_undo.h;
    g_undo.pixels = NULL;
    g_undo.w = g_undo.h = 0;
    g_saved = 0;
    set_message("Undo complete");
    render_frame(g_frame);
}

static int write_all(int fd, const void *buf, int len) {
    const uint8_t *p = (const uint8_t*)buf;
    int done = 0;
    while (done < len) {
        int n = fs_write(fd, p + done, (unsigned int)(len - done));
        if (n <= 0) return 0;
        done += n;
    }
    return 1;
}

static void put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void save_bmp(void) {
    if (!g_edit.pixels || g_edit.w <= 0 || g_edit.h <= 0) {
        set_message("Nothing to save");
        render_frame(g_frame);
        return;
    }

    char out[192];
    strncpy(out, g_path, sizeof(out) - 1);
    out[sizeof(out) - 1] = '\0';
    set_message("Saving BMP...");
    render_frame(g_frame);
    char *dot = NULL;
    for (char *p = out; *p; p++) {
        if (*p == '\\' || *p == '/') dot = NULL;
        else if (*p == '.') dot = p;
    }
    if (dot) strcpy(dot, "-EDIT.BMP");
    else {
        int n = (int)strlen(out);
        snprintf(out + n, sizeof(out) - n, "-EDIT.BMP");
    }

    int iw = g_edit.w, ih = g_edit.h;
    int row_bytes = iw * 3;
    int pad = (4 - (row_bytes & 3)) & 3;
    int stride = row_bytes + pad;
    uint32_t image_size = (uint32_t)stride * ih;
    uint32_t file_size = 54 + image_size;

    uint8_t hdr[54];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B'; hdr[1] = 'M';
    put32(hdr + 2, file_size);
    put32(hdr + 10, 54);
    put32(hdr + 14, 40);
    put32(hdr + 18, (uint32_t)iw);
    put32(hdr + 22, (uint32_t)ih);
    put16(hdr + 26, 1);
    put16(hdr + 28, 24);
    put32(hdr + 34, image_size);
    put32(hdr + 38, 2835);
    put32(hdr + 42, 2835);

    int fd = fs_open(out, FS_O_WRONLY | FS_O_CREAT | FS_O_TRUNC);
    if (fd < 0) {
        /* 示例目录等只读位置不允许创建文件时，依次回退到桌面和临时目录。 */
        const char *desk = getenv("DESKTOP");
        const char *home = getenv("HOME");
        char fallback[160];
        if (desk && desk[0]) {
            snprintf(fallback, sizeof(fallback), "%s", desk);
        } else if (home && home[0]) {
            snprintf(fallback, sizeof(fallback), "%s/desktop", home);
        } else {
            snprintf(fallback, sizeof(fallback), "SYS:/USERS/test/desktop");
        }
        const char *base = strrchr(g_path, '\\');
        const char *slash = strrchr(g_path, '/');
        if (!base || (slash && slash > base)) base = slash;
        base = base ? base + 1 : g_path;
        const char *dot = strrchr(base, '.');
        int stem = dot ? (int)(dot - base) : (int)strlen(base);
        if (stem > 40) stem = 40;
        snprintf(out, sizeof(out), "%s/%.*s-EDIT.BMP",
                 fallback, stem, base);
        fd = fs_open(out, FS_O_WRONLY | FS_O_CREAT | FS_O_TRUNC);
        if (fd < 0) {
            snprintf(out, sizeof(out), "SYS:/TMP/%.*s-EDIT.BMP", stem, base);
            fd = fs_open(out, FS_O_WRONLY | FS_O_CREAT | FS_O_TRUNC);
        }
    }
    if (fd < 0) {
        set_message("Save failed: cannot create in source or Desktop");
        render_frame(g_frame);
        return;
    }

    int ok = write_all(fd, hdr, sizeof(hdr));
    /* 按整幅 BMP 缓冲写入，避免上千次小记录写拖慢保存。 */
    size_t pixel_bytes = (size_t)stride * ih;
    int whole = pixel_bytes <= 8 * 1024 * 1024;
    uint8_t *data = (uint8_t*)malloc(whole ? pixel_bytes : (size_t)stride);
    if (!data) ok = 0;
    for (int y = ih - 1; y >= 0 && ok; y--) {
        uint8_t *row = whole
                     ? data + (size_t)(ih - 1 - y) * stride : data;
        memset(row, 0, (size_t)stride);
        for (int x = 0; x < iw; x++) {
            uint32_t c = g_edit.pixels[(size_t)y * iw + x];
            row[x * 3 + 0] = (uint8_t)(c & 0xFF);
            row[x * 3 + 1] = (uint8_t)((c >> 8) & 0xFF);
            row[x * 3 + 2] = (uint8_t)((c >> 16) & 0xFF);
        }
        if (!whole) ok = write_all(fd, row, stride);
    }
    if (ok && whole) ok = write_all(fd, data, stride * ih);
    free(data);
    fs_close(fd);

    if (ok) {
        g_saved = 1;
        const char *name = strrchr(out, '/');
        const char *bs = strrchr(out, '\\');
        if (!name || (bs && bs > name)) name = bs;
        name = name ? name + 1 : out;
        char msg[96];
        snprintf(msg, sizeof(msg), "Saved %s", name);
        set_message(msg);
    } else {
        set_message("Save failed: write error");
    }
    render_frame(g_frame);
}

static void do_action(int act) {
    switch (act) {
        case ACT_ZOOM_OUT: zoom_by(0.8f); break;
        case ACT_ZOOM_IN:  zoom_by(1.25f); break;
        case ACT_FIT:      zoom_fit(); break;
        case ACT_ACTUAL:   zoom_actual(); break;
        case ACT_ROT_L:
        case ACT_ROT_R:
        case ACT_FLIP_H:
        case ACT_FLIP_V:
        case ACT_GRAY:     apply_transform(act); break;
        case ACT_UNDO:     undo_edit(); break;
        case ACT_SAVE:     save_bmp(); break;
        default: break;
    }
}

static int resize_buffers(int new_w, int new_h) {
    if (new_w < PHOTO_MIN_W) new_w = PHOTO_MIN_W;
    if (new_h < PHOTO_MIN_H) new_h = PHOTO_MIN_H;
    if (new_w > 2048 || new_h > 1536) return 0;
    if (new_w == g_cw && new_h == g_ch) return 1;

    char old_name[20];
    strncpy(old_name, g_shm_name, sizeof(old_name) - 1);
    old_name[sizeof(old_name) - 1] = '\0';

    char new_name[20];
    snprintf(new_name, sizeof(new_name), "ph%d-%d",
             proc_getpid(), ++g_shm_gen);
    int new_size = shm_total_size(new_w, new_h);
    int id = sys_shm_open(new_name, new_size, 0);
    if (id < 0) return 0;
    unsigned int addr = sys_mmap(0, new_size, PROT_READ | PROT_WRITE,
                                MAP_SHARED, id, 0);
    if ((int)addr <= 0) return 0;

    struct shm_hdr *nh = (struct shm_hdr*)addr;
    memset(nh, 0, SHM_HDR_SIZE);
    nh->cur_x0 = SHM_DIRTY_EMPTY;
    nh->pub_x0 = SHM_DIRTY_EMPTY;
    unsigned int *np = (unsigned int*)(addr + SHM_HDR_SIZE);

    struct wm_resize_request req;
    memset(&req, 0, sizeof(req));
    req.magic = WM_MAGIC;
    req.type = WM_REQ_RESIZE;
    req.owner_pid = proc_getpid();
    strncpy(req.old_shm, old_name, sizeof(req.old_shm) - 1);
    strncpy(req.new_shm, new_name, sizeof(req.new_shm) - 1);
    req.new_w = (uint32_t)new_w;
    req.new_h = (uint32_t)new_h;
    if (pipe_write(g_inbox, &req, sizeof(req)) != sizeof(req)) {
        sys_munmap(addr, new_size);
        return 0;
    }

    sys_munmap((unsigned int)g_hdr, g_map_size);
    g_hdr = nh;
    g_pixels = np;
    g_map_size = new_size;
    g_cw = new_w;
    g_ch = new_h;
    strncpy(g_shm_name, new_name, sizeof(g_shm_name) - 1);
    g_shm_name[sizeof(g_shm_name) - 1] = '\0';
    return 1;
}

int main(int argc, char **argv) {
    if (argc < 2) return 1;
    strncpy(g_path, argv[1], sizeof(g_path) - 1);
    g_path[sizeof(g_path) - 1] = '\0';

    for (int i = 0; i < 2000; i++) {
        g_inbox = pipe_open(WM_INBOX_NAME, 1);
        if (g_inbox >= 0) break;
        sys_sleep_ms(5);
    }
    if (g_inbox < 0) return 1;

    wm_font_load();
    memset(&g_anim, 0, sizeof(g_anim));
    g_anim_ok = image_load_anim(&g_anim, argv[1]);

    if (g_anim_ok && g_anim.w > 0 && g_anim.h > 0) {
        int cw = g_anim.w;
        int ch = g_anim.h + PHOTO_TOOLBAR_H + PHOTO_STATUS_H + 40;
        if (cw > 1000) { ch = ch * 1000 / cw; cw = 1000; }
        if (ch > 700) { cw = cw * 700 / ch; ch = 700; }
        if (cw < 720) cw = 720;
        if (ch < 520) ch = 520;
        g_cw = cw; g_ch = ch;
    }

    int pid = proc_getpid();
    snprintf(g_shm_name, sizeof(g_shm_name), "photos-%d", pid);
    snprintf(g_ev_name, sizeof(g_ev_name), "photos-ev-%d", pid);

    const char *base = argv[1];
    for (const char *p = argv[1]; *p; p++)
        if (*p == '\\' || *p == '/') base = p + 1;
    char title[80];
    snprintf(title, sizeof(title), "Photos - %s", base);
    if (create_window(title) < 0) {
        if (g_anim_ok) image_anim_free(&g_anim);
        return 1;
    }

    /* photos <file> [外框alpha] [内容alpha]
     * 省略内容 alpha 时与外框一致；0 / 255 都表示不透明，
     * 1..254 为透出桌面的程度。 */
    if (argc >= 3) {
        int fa = atoi(argv[2]);
        int ca = (argc >= 4) ? atoi(argv[3]) : fa;
        if (fa < 0) fa = 0;
        if (fa > 255) fa = 255;
        if (ca < 0) ca = 0;
        if (ca > 255) ca = 255;
        struct wm_set_alpha_request ar;
        memset(&ar, 0, sizeof(ar));
        ar.magic = WM_MAGIC; ar.type = WM_REQ_SET_ALPHA;
        ar.owner_pid = proc_getpid();
        ar.alpha = (uint32_t)fa;
        ar.content_alpha = (uint32_t)ca;
        strncpy(ar.shm_name, g_shm_name, sizeof(ar.shm_name) - 1);
        pipe_write(g_inbox, &ar, sizeof(ar));
    }

    g_frame = 0;
    render_frame(0);
    if (g_anim_ok && g_anim.count > 1) {
        int d = g_anim.frames[0].delay_ms;
        g_next_ms = d > 0 ? d : 100;
    }

    int done = 0;
    while (!done) {
        struct wm_event ev;
        while (g_ev >= 0 && pipe_avail(g_ev) >= (int)sizeof(ev)) {
            if (pipe_read(g_ev, &ev, sizeof(ev)) != sizeof(ev)) break;
            if (ev.type == WM_EV_CLOSE_REQUEST || ev.type == WM_EV_CLOSE ||
                (ev.type == WM_EV_KEY && ev.code == 27)) {
                done = 1;
                break;
            }
            if (ev.type == WM_EV_RESIZE) {
                if (resize_buffers((int)ev.code, (int)ev.extra))
                    render_frame(g_frame);
            } else if (ev.type == WM_EV_WHEEL) {
                if (ev.code > 0) zoom_by(1.15f);
                else if (ev.code < 0) zoom_by(0.87f);
            } else if (ev.type == WM_EV_MOUSE_MOVE) {
                int act = button_at(ev.x, ev.y);
                if (act != g_hover_action) {
                    g_hover_action = act;
                    render_frame(g_frame);
                }
                if (g_dragging) {
                    int dx = ev.x - g_drag_last_x;
                    int dy = ev.y - g_drag_last_y;
                    g_drag_last_x = ev.x;
                    g_drag_last_y = ev.y;
                    if (dx || dy) {
                        g_pan_x += dx;
                        g_pan_y += dy;
                        g_fit = 0;
                        render_frame(g_frame);
                    }
                }
            } else if (ev.type == WM_EV_MOUSE_DOWN) {
                if (!(ev.code & WM_BTN_LEFT)) continue;
                int act = button_at(ev.x, ev.y);
                if (act >= 0 && button_enabled(act)) {
                    do_action(act);
                } else if (ev.y >= PHOTO_TOOLBAR_H &&
                           ev.y < g_ch - PHOTO_STATUS_H) {
                    if (g_fit) {
                        int iw, ih;
                        if (image_size(&iw, &ih)) {
                            g_scale = fit_scale_for(iw, ih,
                                g_ch - PHOTO_TOOLBAR_H - PHOTO_STATUS_H);
                            g_fit = 0;
                        }
                    }
                    g_dragging = 1;
                    g_drag_last_x = ev.x;
                    g_drag_last_y = ev.y;
                }
            } else if (ev.type == WM_EV_MOUSE_UP) {
                g_dragging = 0;
            } else if (ev.type == WM_EV_MOUSE_LEAVE) {
                g_dragging = 0;
                if (g_hover_action >= 0) {
                    g_hover_action = -1;
                    render_frame(g_frame);
                }
            } else if (ev.type == WM_EV_KEY) {
                if (ev.code == '+' || ev.code == '=') zoom_by(1.25f);
                else if (ev.code == '-') zoom_by(0.8f);
                else if (ev.code == '0') zoom_actual();
                else if (ev.code == 'f' || ev.code == 'F') zoom_fit();
                else if (ev.code == 'z' || ev.code == 'Z' || ev.code == 26) {
                    if (ev.extra & WM_MOD_CTRL) undo_edit();
                } else if (ev.code == 's' || ev.code == 'S' || ev.code == 19) {
                    if (ev.extra & WM_MOD_CTRL || ev.code == 19) save_bmp();
                } else if (ev.code == 'r' || ev.code == 'R') {
                    apply_transform((ev.extra & WM_MOD_SHIFT)
                                    ? ACT_ROT_L : ACT_ROT_R);
                } else if (ev.code == 'h' || ev.code == 'H') {
                    apply_transform(ACT_FLIP_H);
                } else if (ev.code == 'v' || ev.code == 'V') {
                    apply_transform(ACT_FLIP_V);
                } else if (ev.code == 'g' || ev.code == 'G') {
                    apply_transform(ACT_GRAY);
                }
            }
        }
        if (done) break;

        if (g_anim_ok && g_anim.count > 1 && !g_edit.pixels) {
            g_elapsed += 5;
            if (g_elapsed >= g_next_ms) {
                g_elapsed = 0;
                g_frame = (g_frame + 1) % g_anim.count;
                int d = g_anim.frames[g_frame].delay_ms;
                g_next_ms = d > 0 ? d : 100;
                render_frame(g_frame);
            }
        }
        sys_sleep_ms(5);
    }

    struct wm_destroy_request dr;
    memset(&dr, 0, sizeof(dr));
    dr.magic = WM_MAGIC; dr.type = WM_REQ_DESTROY; dr.owner_pid = proc_getpid();
    strncpy(dr.shm_name, g_shm_name, sizeof(dr.shm_name) - 1);
    if (g_inbox >= 0) pipe_write(g_inbox, &dr, sizeof(dr));

    if (g_hdr) sys_munmap((unsigned int)g_hdr, g_map_size);
    if (g_ev >= 0) pipe_close(g_ev);
    if (g_anim_ok) image_anim_free(&g_anim);
    if (g_edit.pixels) image_free(&g_edit);
    if (g_undo.pixels) image_free(&g_undo);
    return 0;
}
