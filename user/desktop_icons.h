#ifndef DESKTOP_ICONS_H
#define DESKTOP_ICONS_H

#include "syscall.h"
#include "stdlib.h"
#include "string.h"
#include "stdio.h"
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
    char asset[256];
    struct mui_bitmap image;
    int fallback;
};

static struct custom_icon g_custom_icons[ICON_CUSTOM_COUNT];

#define ICON_DB_MAGIC   0x49434E31u
#define ICON_DB_VERSION 1u

struct icon_record {
    char path[256];
    uint32_t slot;
    uint32_t fallback;
};

struct icon_catalog {
    uint32_t magic;
    uint32_t version;
    uint32_t count;
    struct icon_record records[ICON_CUSTOM_COUNT];
};

static struct icon_catalog g_icon_catalog;
static char g_icon_home[256];
static char g_icon_db_path[256];

static void icon_normalize_path(char *path) {
    for (; *path; path++)
        if (*path == '/') *path = '\\';
}

static int icon_path_is_same_or_child(const char *path, const char *root) {
    size_t n = strlen(root);
    if (strncmp(path, root, n) != 0) return 0;
    return path[n] == '\0' || path[n] == '\\';
}

static int icon_record_find(const char *path) {
    char normalized[256];
    if (!path || strlen(path) >= sizeof(normalized)) return -1;
    strcpy(normalized, path);
    icon_normalize_path(normalized);
    for (int i = 0; i < ICON_CUSTOM_COUNT; i++)
        if (g_icon_catalog.records[i].path[0] &&
            strcmp(g_icon_catalog.records[i].path, normalized) == 0)
            return i;
    return -1;
}

static int icon_asset_path(uint32_t slot, char *out, int out_size) {
    int n = snprintf(out, out_size, "%s\\.desktop-icon-%03u.bmp",
                     g_icon_home, (unsigned int)slot);
    return n >= 0 && n < out_size ? 0 : -1;
}

static int icon_file_copy(const char *source, const char *target) {
    char normalized_source[256], normalized_target[256];
    if (strlen(source) >= sizeof(normalized_source) ||
        strlen(target) >= sizeof(normalized_target))
        return -1;
    strcpy(normalized_source, source);
    strcpy(normalized_target, target);
    icon_normalize_path(normalized_source);
    icon_normalize_path(normalized_target);
    if (strcmp(normalized_source, normalized_target) == 0) return 0;

    int in = fs_open(source, FS_O_RDONLY);
    if (in < 0) return -1;
    int out = fs_open(target, FS_O_WRONLY | FS_O_CREAT | FS_O_TRUNC);
    if (out < 0) {
        fs_close(in);
        return -1;
    }

    char buf[512];
    int result = 0;
    for (;;) {
        int n = fs_read(in, buf, sizeof(buf));
        if (n < 0) { result = -1; break; }
        if (n == 0) break;
        int offset = 0;
        while (offset < n) {
            int written = fs_write(out, buf + offset, n - offset);
            if (written <= 0) { result = -1; break; }
            offset += written;
        }
        if (result < 0) break;
    }
    if (fs_close(in) < 0) result = -1;
    if (fs_close(out) < 0) result = -1;
    return result;
}

static int icon_catalog_save(void) {
    if (!g_icon_db_path[0]) return -1;
    int fd = fs_open(g_icon_db_path, FS_O_WRONLY | FS_O_CREAT | FS_O_TRUNC);
    if (fd < 0) return -1;
    const char *data = (const char *)&g_icon_catalog;
    int left = sizeof(g_icon_catalog);
    int result = 0;
    while (left > 0) {
        int n = fs_write(fd, data, left);
        if (n <= 0) { result = -1; break; }
        data += n;
        left -= n;
    }
    if (fs_close(fd) < 0) result = -1;
    return result;
}

static int icon_catalog_load(void) {
    memset(&g_icon_catalog, 0, sizeof(g_icon_catalog));
    g_icon_catalog.magic = ICON_DB_MAGIC;
    g_icon_catalog.version = ICON_DB_VERSION;
    int fd = fs_open(g_icon_db_path, FS_O_RDONLY);
    if (fd < 0) return 0;
    char *data = (char *)&g_icon_catalog;
    int left = sizeof(g_icon_catalog);
    while (left > 0) {
        int n = fs_read(fd, data, left);
        if (n <= 0) break;
        data += n;
        left -= n;
    }
    fs_close(fd);
    if (left != 0 || g_icon_catalog.magic != ICON_DB_MAGIC ||
        g_icon_catalog.version != ICON_DB_VERSION ||
        g_icon_catalog.count > ICON_CUSTOM_COUNT) {
        memset(&g_icon_catalog, 0, sizeof(g_icon_catalog));
        g_icon_catalog.magic = ICON_DB_MAGIC;
        g_icon_catalog.version = ICON_DB_VERSION;
        dprintf(2, "desktop: invalid icon catalog; starting empty\n");
        return -1;
    }
    for (int i = 0; i < ICON_CUSTOM_COUNT; i++) {
        struct icon_record *record = &g_icon_catalog.records[i];
        if (!record->path[0]) continue;
        if (!memchr(record->path, '\0', sizeof(record->path)) ||
            record->slot >= ICON_CUSTOM_COUNT) {
            memset(&g_icon_catalog, 0, sizeof(g_icon_catalog));
            g_icon_catalog.magic = ICON_DB_MAGIC;
            g_icon_catalog.version = ICON_DB_VERSION;
            dprintf(2, "desktop: invalid icon catalog record\n");
            return -1;
        }
    }
    return 0;
}

static int icon_catalog_configure(const char *home) {
    if (!home || !home[0] || strlen(home) >= sizeof(g_icon_home)) return -1;
    strcpy(g_icon_home, home);
    icon_normalize_path(g_icon_home);
    int n = snprintf(g_icon_db_path, sizeof(g_icon_db_path),
                     "%s\\.desktop-icons", g_icon_home);
    if (n < 0 || n >= (int)sizeof(g_icon_db_path)) return -1;
    return icon_catalog_load();
}

static int icon_catalog_register(const char *path, const char *bmp,
                                 int fallback) {
    char normalized[256];
    if (!path || !path[0] || strlen(path) >= sizeof(normalized) ||
        !g_icon_home[0])
        return -1;
    strcpy(normalized, path);
    icon_normalize_path(normalized);

    int index = icon_record_find(normalized);
    uint32_t slot = UINT32_MAX;
    if (index >= 0) {
        slot = g_icon_catalog.records[index].slot;
    } else {
        for (int i = 0; i < ICON_CUSTOM_COUNT; i++)
            if (!g_icon_catalog.records[i].path[0]) { index = i; break; }
        if (index < 0) return -1;
        uint8_t used[ICON_CUSTOM_COUNT] = {0};
        for (int i = 0; i < ICON_CUSTOM_COUNT; i++) {
            if (g_icon_catalog.records[i].path[0] &&
                g_icon_catalog.records[i].slot < ICON_CUSTOM_COUNT)
                used[g_icon_catalog.records[i].slot] = 1;
        }
        for (uint32_t i = 0; i < ICON_CUSTOM_COUNT; i++)
            if (!used[i]) { slot = i; break; }
        if (slot == UINT32_MAX) return -1;
    }

    char asset[256];
    if (icon_asset_path(slot, asset, sizeof(asset)) < 0 ||
        icon_file_copy(bmp, asset) < 0)
        return -1;

    struct icon_record *record = &g_icon_catalog.records[index];
    struct icon_record previous = *record;
    int was_empty = !record->path[0];
    memset(record, 0, sizeof(*record));
    strncpy(record->path, normalized, sizeof(record->path) - 1);
    record->slot = slot;
    record->fallback = (uint32_t)fallback;
    if (was_empty) g_icon_catalog.count++;
    if (icon_catalog_save() < 0) {
        *record = previous;
        if (was_empty && g_icon_catalog.count) g_icon_catalog.count--;
        return -1;
    }
    return index;
}

static int icon_catalog_rebase_path(const char *old_path,
                                    const char *new_path) {
    char old_normalized[256], new_normalized[256];
    if (!old_path || !new_path ||
        strlen(old_path) >= sizeof(old_normalized) ||
        strlen(new_path) >= sizeof(new_normalized))
        return -1;
    strcpy(old_normalized, old_path);
    strcpy(new_normalized, new_path);
    icon_normalize_path(old_normalized);
    icon_normalize_path(new_normalized);
    size_t old_len = strlen(old_normalized);
    int changed = 0;
    for (int i = 0; i < ICON_CUSTOM_COUNT; i++) {
        char *path = g_icon_catalog.records[i].path;
        if (!path[0] || !icon_path_is_same_or_child(path, old_normalized))
            continue;
        char updated[256];
        int n = snprintf(updated, sizeof(updated), "%s%s", new_normalized,
                         path + old_len);
        if (n < 0 || n >= (int)sizeof(updated)) continue;
        strcpy(path, updated);
        changed++;
    }
    for (int i = 0; i < ICON_CUSTOM_COUNT; i++) {
        char *path = g_custom_icons[i].source;
        if (!path[0] || !icon_path_is_same_or_child(path, old_normalized))
            continue;
        char updated[256];
        int n = snprintf(updated, sizeof(updated), "%s%s", new_normalized,
                         path + old_len);
        if (n >= 0 && n < (int)sizeof(updated)) strcpy(path, updated);
    }
    if (changed && icon_catalog_save() < 0) {
        dprintf(2, "desktop: could not save renamed icon paths\n");
        return -1;
    }
    return changed;
}

static int icon_catalog_forget_path(const char *target_path) {
    char normalized[256];
    if (!target_path || strlen(target_path) >= sizeof(normalized)) return -1;
    strcpy(normalized, target_path);
    icon_normalize_path(normalized);
    int changed = 0;
    for (int i = 0; i < ICON_CUSTOM_COUNT; i++) {
        struct icon_record *record = &g_icon_catalog.records[i];
        if (!record->path[0] ||
            !icon_path_is_same_or_child(record->path, normalized))
            continue;
        memset(record, 0, sizeof(*record));
        if (g_icon_catalog.count) g_icon_catalog.count--;
        changed++;
    }
    for (int i = 0; i < ICON_CUSTOM_COUNT; i++) {
        struct custom_icon *icon = &g_custom_icons[i];
        if (icon->source[0] &&
            icon_path_is_same_or_child(icon->source, normalized)) {
            mui_bmp_free(&icon->image);
            memset(icon, 0, sizeof(*icon));
        }
    }
    if (changed && icon_catalog_save() < 0) {
        dprintf(2, "desktop: could not save removed icon associations\n");
        return -1;
    }
    return changed;
}

static void icons_pin(struct mui_bitmap *img, unsigned int *dst) {
    if (!img->pixels) return;
    if (img->w <= 0 || img->h <= 0 || img->w * img->h > 256 * 256) return;
    memcpy(dst, img->pixels, (size_t)img->w * img->h * 4);
    img->pixels = dst;       /* 原加载缓冲不在这里释放，数据已复制到 BSS */
}

static void icons_load(void) {
    mui_bmp_load_icon(&g_img_folder, "SYS:\\SHARE\\ICONS\\FOLDER.BMP");
    mui_bmp_load_icon(&g_img_exec, "SYS:\\SHARE\\ICONS\\EXEC.BMP");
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
    char normalized[256];
    if (strlen(source) >= sizeof(normalized)) return -1;
    strcpy(normalized, source);
    icon_normalize_path(normalized);

    for (int i = 0; i < ICON_CUSTOM_COUNT; i++) {
        if (g_custom_icons[i].source[0] &&
            strcmp(g_custom_icons[i].source, normalized) == 0)
            return i;
    }

    for (int i = 0; i < ICON_CUSTOM_COUNT; i++) {
        if (g_custom_icons[i].source[0]) continue;
        int record_index = icon_record_find(normalized);
        char icon_path[256];
        if (record_index >= 0) {
            struct icon_record *record =
                &g_icon_catalog.records[record_index];
            fallback = (int)record->fallback;
            if (icon_asset_path(record->slot, icon_path,
                                sizeof(icon_path)) < 0)
                return -1;
        } else {
            int n = snprintf(icon_path, sizeof(icon_path), "%s.bmp", normalized);
            if (n < 0 || n >= (int)sizeof(icon_path)) return -1;
        }
        if (!mui_bmp_load_icon(&g_custom_icons[i].image, icon_path)) return -1;
        if (g_custom_icons[i].image.w > 256 ||
            g_custom_icons[i].image.h > 256) {
            mui_bmp_free(&g_custom_icons[i].image);
            return -1;
        }
        strncpy(g_custom_icons[i].source, normalized,
                sizeof(g_custom_icons[i].source) - 1);
        strncpy(g_custom_icons[i].asset, icon_path,
                sizeof(g_custom_icons[i].asset) - 1);
        g_custom_icons[i].fallback = fallback;
        if (record_index < 0 && g_icon_home[0] &&
            icon_catalog_register(normalized, icon_path, fallback) < 0)
            dprintf(2, "desktop: could not import legacy icon for %s\n",
                    normalized);
        return i;
    }
    return -1;
}

static int icon_reload_path(const char *source, int fallback) {
    if (!source || !source[0]) return -1;
    char normalized[256];
    if (strlen(source) >= sizeof(normalized)) return -1;
    strcpy(normalized, source);
    icon_normalize_path(normalized);
    for (int i = 0; i < ICON_CUSTOM_COUNT; i++) {
        if (g_custom_icons[i].source[0] &&
            strcmp(g_custom_icons[i].source, normalized) == 0) {
            mui_bmp_free(&g_custom_icons[i].image);
            memset(&g_custom_icons[i], 0, sizeof(g_custom_icons[i]));
            break;
        }
    }
    return icon_custom_index(normalized, fallback);
}

static int icon_set_path(const char *target, const char *bmp, int fallback) {
    if (icon_catalog_register(target, bmp, fallback) < 0) return -1;
    return icon_reload_path(target, fallback) >= 0 ? 0 : -1;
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
