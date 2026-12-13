/* libtext/atlas.c —— 8bpp 字形图集（shelf 装箱）。
 *
 * 1024×1024 单通道（覆盖率），1MB。所有字形位图（LEGACY/GRAY/LCD 三相位）
 * 都落在这里，`text_glyph()` 返回的 cov 指针直接指向图集内部，
 * stride 固定为 TEXT_ATLAS_W，因此渲染路径不再有 per-glyph 的 malloc/拷贝。
 *
 * 淘汰策略：shelf 装箱无法原地回收单槽，图集满时按"整代回收"处理——
 * 清空图集并重新按需装入，统计里记为 evictions。1MB 大约能放 4000 个
 * 16×16 单元，正常桌面会话（几百个不同字形）几乎不会触发。
 */
#include "libtext/text.h"
#include "string.h"

static uint8_t g_atlas[TEXT_ATLAS_W * TEXT_ATLAS_H];

static int g_shelf_x;        /* 当前 shelf 的下一个空闲列 */
static int g_shelf_y;        /* 当前 shelf 的起始行 */
static int g_shelf_h;        /* 当前 shelf 的高度 */
static int g_atlas_failed;   /* 1 = 本代已满且重置过，再失败就交给调用方兜底 */
static uint32_t g_atlas_gen = 1;   /* 每次重置 +1，调用方据此作废旧坐标 */
static int g_atlas_dirty;          /* 写过东西才需要在 reset 时清零 */

uint8_t *text_atlas_buffer(void) { return g_atlas; }

uint32_t text_atlas_generation(void) { return g_atlas_gen; }

void text_atlas_reset(void) {
    g_atlas_gen++;
    /* 新进程的图集本来就是 BSS 零页，第一次 reset 不必清 1MB */
    if (g_atlas_dirty) memset(g_atlas, 0, sizeof(g_atlas));
    g_atlas_dirty = 0;
    g_shelf_x = 0;
    g_shelf_y = 0;
    g_shelf_h = 0;
    g_atlas_failed = 0;
}

/* 分配一个 w×h 的单元。成功返回 1 并给出左上角坐标。 */
int text_atlas_alloc(int w, int h, int *x, int *y) {
    if (w <= 0 || h <= 0 || w > TEXT_ATLAS_W || h > TEXT_ATLAS_H) return 0;

    for (int attempt = 0; attempt < 2; attempt++) {
        /* 需要新 shelf：高度取本字形高度，宽度从 0 重新排 */
        if (g_shelf_h == 0 || h > g_shelf_h) {
            if (g_shelf_h != 0) g_shelf_y += g_shelf_h;
            g_shelf_h = h;
            g_shelf_x = 0;
        }
        if (g_shelf_y + g_shelf_h > TEXT_ATLAS_H) {
            if (attempt == 0) {
                text_atlas_reset();
                continue;              /* 回收一代再试一次 */
            }
            return 0;
        }
        if (g_shelf_x + w > TEXT_ATLAS_W) {
            g_shelf_y += g_shelf_h;
            g_shelf_h = h;
            g_shelf_x = 0;
            if (g_shelf_y + g_shelf_h > TEXT_ATLAS_H) {
                if (attempt == 0) {
                    text_atlas_reset();
                    continue;
                }
                return 0;
            }
        }
        *x = g_shelf_x;
        *y = g_shelf_y;
        g_shelf_x += w;
        return 1;
    }
    return 0;
}

/* 把临时缓冲（stride 为 src_stride）拷进图集单元。 */
void text_atlas_store(int x, int y, int w, int h,
                      const uint8_t *src, int src_stride) {
    if (x < 0 || y < 0 || w <= 0 || h <= 0) return;
    if (x + w > TEXT_ATLAS_W || y + h > TEXT_ATLAS_H) return;
    g_atlas_dirty = 1;
    for (int r = 0; r < h; r++)
        memcpy(g_atlas + (size_t)(y + r) * TEXT_ATLAS_W + x,
               src + (size_t)r * src_stride, (size_t)w);
}
