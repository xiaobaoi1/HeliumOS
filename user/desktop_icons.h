#ifndef DESKTOP_ICONS_H
#define DESKTOP_ICONS_H

#include "syscall.h"
#include "stdlib.h"
#include "string.h"
#include "desktop_gfx.h"
#include "methylui/mui_bmpload.h"
#include "methylui/mui_surface.h"

/* 图标位图。加载由 MUI 的 mui_bmp_load 完成，这里只保存结果。 */
static struct mui_bitmap g_img_folder = {0};
static struct mui_bitmap g_img_exec = {0};

/* 图标像素固定在 BSS，避免后续 mmap/munmap 把图标缓冲误解除映射。 */
static unsigned int g_folder_icon_px[256 * 256];
static unsigned int g_exec_icon_px[256 * 256];

#define ICON_CUSTOM_BASE 16
#define ICON_CUSTOM_COUNT 128

struct custom_icon {
    char source[256];
    struct mui_bitmap image;
    int fallback;
};

static struct custom_icon g_custom_icons[ICON_CUSTOM_COUNT];

static void icons_pin(struct mui_bitmap *img, unsigned int *dst) {
    if (!img->pixels) return;
    if (img->w <= 0 || img->h <= 0 || img->w * img->h > 256 * 256) return;
    memcpy(dst, img->pixels, (size_t)img->w * img->h * 4);
    img->pixels = dst;       /* 原加载缓冲不在这里释放，数据已复制到 BSS */
}

static void icons_load(void) {
    mui_bmp_load_icon(&g_img_folder, "SYS:\\folder.bmp");
    mui_bmp_load_icon(&g_img_exec, "SYS:\\exec.bmp");
    icons_pin(&g_img_folder, g_folder_icon_px);
    icons_pin(&g_img_exec, g_exec_icon_px);
}

/* 壁纸/图标绘制是裸像素缓冲，这里临时包一个 surface 交给 mui_bmp_blit。 */
static void icon_blit(struct mui_bitmap *img, unsigned int *pixels, int pw,
                      int ph, int px, int py, int size) {
    if (!img->pixels || !pixels || pw <= 0 || ph <= 0 || size <= 0) return;

    struct mui_surface s;
    memset(&s, 0, sizeof(s));
    s.pixels = pixels;
    s.w = pw;
    s.h = ph;
    s.hdr = NULL;
    mui_bmp_blit(img, &s, px, py, size, size);
}

/* ==================== 图标渲染 ==================== */

static void icon_draw_folder_large(unsigned int *pixels, int pw, int ph,
                                   int px, int py, int size) {
    if (g_img_folder.pixels) {
        icon_blit(&g_img_folder, pixels, pw, ph, px, py, size);
        return;
    }
    int mid = size / 2;
    int q = size / 4;
    gfx_fill_rect(pixels, pw, ph, px, py, mid, q, 0xD4A017);
    gfx_fill_rect(pixels, pw, ph, px, py + q, size, size - q, 0xFFCA28);
    gfx_fill_rect(pixels, pw, ph, px + size/4, py + size*2/3, size/2, size/3, 0x1E88E5);
    gfx_fill_rect(pixels, pw, ph, px + size*1/3, py + size*5/6, size/3, 1, 0x0D47A1);
}

static void icon_draw_exec_large(unsigned int *pixels, int pw, int ph,
                                 int px, int py, int size) {
    if (g_img_exec.pixels) {
        icon_blit(&g_img_exec, pixels, pw, ph, px, py, size);
        return;
    }
    gfx_fill_rect(pixels, pw, ph, px, py, size, size, 0xE0E0E0);
    gfx_fill_rect(pixels, pw, ph, px + 4, py + 4, size - 8, size - 8, 0x424242);
}

static void icon_draw_folder_small(unsigned int *pixels, int pw, int ph,
                                   int px, int py) {
    if (g_img_folder.pixels) {
        icon_blit(&g_img_folder, pixels, pw, ph, px, py, 16);
        return;
    }
    gfx_fill_rect(pixels, pw, ph, px, py, 8, 4, 0xD4A017);
    gfx_fill_rect(pixels, pw, ph, px, py + 4, 16, 12, 0xFFCA28);
    gfx_fill_rect(pixels, pw, ph, px + 4, py + 10, 8, 6, 0x1E88E5);
    gfx_fill_rect(pixels, pw, ph, px + 6, py + 13, 4, 1, 0x0D47A1);
}

static void icon_draw_exec_small(unsigned int *pixels, int pw, int ph,
                                 int px, int py) {
    if (g_img_exec.pixels) {
        icon_blit(&g_img_exec, pixels, pw, ph, px, py, 16);
        return;
    }
    gfx_fill_rect(pixels, pw, ph, px + 2, py + 2, 12, 12, 0x424242);
}

static void icon_draw_file_small(unsigned int *pixels, int pw, int ph,
                                 int px, int py) {
    gfx_fill_rect(pixels, pw, ph, px + 2, py, 12, 16, 0xFFFFFF);
    for (int y = 4; y < 14; y += 4)
        gfx_fill_rect(pixels, pw, ph, px + 4, py + y, 8, 1, 0x9E9E9E);
}

static int icon_custom_index(const char *source, int fallback) {
    if (!source || !source[0]) return -1;

    for (int i = 0; i < ICON_CUSTOM_COUNT; i++) {
        if (g_custom_icons[i].source[0] &&
            strcmp(g_custom_icons[i].source, source) == 0)
            return i;
    }

    char icon_path[256];
    int n = snprintf(icon_path, sizeof(icon_path), "%s.bmp", source);
    if (n < 0 || n >= (int)sizeof(icon_path)) return -1;

    for (int i = 0; i < ICON_CUSTOM_COUNT; i++) {
        if (g_custom_icons[i].source[0]) continue;
        if (!mui_bmp_load_icon(&g_custom_icons[i].image, icon_path))
            return -1;
        strncpy(g_custom_icons[i].source, source,
                sizeof(g_custom_icons[i].source) - 1);
        g_custom_icons[i].fallback = fallback;
        return i;
    }
    return -1;
}

static int icon_reload_path(const char *source, int fallback) {
    if (!source || !source[0]) return -1;
    for (int i = 0; i < ICON_CUSTOM_COUNT; i++) {
        if (g_custom_icons[i].source[0] &&
            strcmp(g_custom_icons[i].source, source) == 0) {
            mui_bmp_free(&g_custom_icons[i].image);
            memset(&g_custom_icons[i], 0, sizeof(g_custom_icons[i]));
            break;
        }
    }
    return icon_custom_index(source, fallback);
}

static int icon_for_path(const char *path, int fallback) {
    int index = icon_custom_index(path, fallback);
    return index >= 0 ? ICON_CUSTOM_BASE + index : fallback;
}

static int icon_effective_type(int icon) {
    if (icon >= ICON_CUSTOM_BASE &&
        icon < ICON_CUSTOM_BASE + ICON_CUSTOM_COUNT)
        return g_custom_icons[icon - ICON_CUSTOM_BASE].fallback;
    return icon;
}

static void icon_draw_custom(unsigned int *pixels, int pw, int ph,
                             int px, int py, int size, int icon) {
    int index = icon - ICON_CUSTOM_BASE;
    if (index < 0 || index >= ICON_CUSTOM_COUNT ||
        !g_custom_icons[index].image.pixels) return;
    icon_blit(&g_custom_icons[index].image, pixels, pw, ph, px, py, size);
}

static void icon_draw_small_for_path(const char *path, int fallback,
                                     unsigned int *pixels, int pw, int ph,
                                     int px, int py) {
    int icon = icon_for_path(path, fallback);
    if (icon >= ICON_CUSTOM_BASE)
        icon_draw_custom(pixels, pw, ph, px, py, 16, icon);
    else if (fallback == 1)
        icon_draw_folder_small(pixels, pw, ph, px, py);
    else if (fallback == 2)
        icon_draw_exec_small(pixels, pw, ph, px, py);
    else
        icon_draw_file_small(pixels, pw, ph, px, py);
}

static void icon_draw_large_for_path(const char *path, int fallback,
                                     unsigned int *pixels, int pw, int ph,
                                     int px, int py, int size) {
    int icon = icon_for_path(path, fallback);
    if (icon >= ICON_CUSTOM_BASE)
        icon_draw_custom(pixels, pw, ph, px, py, size, icon);
    else if (fallback == 1)
        icon_draw_folder_large(pixels, pw, ph, px, py, size);
    else if (fallback == 2)
        icon_draw_exec_large(pixels, pw, ph, px, py, size);
    else {
        gfx_fill_rect(pixels, pw, ph, px + size / 6, py,
                      size * 2 / 3, size, 0xFFFFFF);
        for (int y = size / 6; y < size - size / 8; y += size / 6)
            gfx_fill_rect(pixels, pw, ph, px + size / 4, py + y,
                          size / 2, 2, 0x9E9E9E);
    }
}
#endif
