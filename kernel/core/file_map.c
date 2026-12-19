#include <file_map.h>
#include <memory_layout.h>
#include <pmm.h>
#include <heap.h>
#include <fat32.h>
#include <string.h>
#include <errno.h>

static struct file_mapping g_file_maps[FILE_MAP_MAX];

void file_map_init(void) {
    memset(g_file_maps, 0, sizeof(g_file_maps));
}

struct file_mapping *file_map_get(struct volume *vol, uint32_t first_cluster, uint32_t size) {
    /* 1. 查找是否已缓存 */
    for (int i = 0; i < FILE_MAP_MAX; i++) {
        if (g_file_maps[i].used &&
            g_file_maps[i].vol == vol &&
            g_file_maps[i].first_cluster == first_cluster) {
            return &g_file_maps[i];
        }
    }

    /* 2. 分配新节点 */
    for (int i = 0; i < FILE_MAP_MAX; i++) {
        if (!g_file_maps[i].used) {
            struct file_mapping *fm = &g_file_maps[i];
            memset(fm, 0, sizeof(*fm));
            fm->used = 1;
            fm->refcount = 0;
            fm->vol = vol;
            fm->first_cluster = first_cluster;
            fm->file_size = size;
            fm->num_pages = (size + 4095) / 4096;
            if (fm->num_pages > 0) {
                fm->pages = (uint32_t*)kmalloc(fm->num_pages * sizeof(uint32_t));
                if (!fm->pages) {
                    fm->used = 0;
                    return NULL;
                }
                memset(fm->pages, 0, fm->num_pages * sizeof(uint32_t));
            }
            return fm;
        }
    }

    return NULL; /* 池满 */
}

void file_map_ref(struct file_mapping *fm) {
    if (fm) fm->refcount++;
}

void file_map_unref(struct file_mapping *fm) {
    if (!fm || fm->refcount <= 0) return;
    fm->refcount--;
    if (fm->refcount == 0) {
        for (uint32_t i = 0; i < fm->num_pages; i++) {
            if (fm->pages[i]) pmm_free_page(fm->pages[i]);
        }
        if (fm->pages) kfree(fm->pages);
        if (fm->clusters) kfree(fm->clusters);
        fm->used = 0;
    }
}

/* 大字体/图片映射的缺页很分散。若每次都从首簇遍历 FAT 链，
 * 后部页面会产生大量重复 FAT 读；这里只建立一次簇号表。 */
static int ensure_cluster_map(struct file_mapping *fm,
                              struct fat32_volume *fvol) {
    if (fm->clusters) return 0;
    uint32_t cluster_size = fvol->bpb.sectors_per_cluster *
                            fvol->bpb.bytes_per_sector;
    if (!cluster_size) return -1;
    uint32_t need = (fm->file_size + cluster_size - 1) / cluster_size;
    if (need == 0 || need > 65536) return -1;

    fm->clusters = (uint32_t*)kmalloc(need * sizeof(uint32_t));
    if (!fm->clusters) return -1;
    if (fat32_build_cluster_map(fvol, fm->first_cluster, fm->file_size,
                                fm->clusters, need) < 0) {
        kfree(fm->clusters);
        fm->clusters = NULL;
        return -1;
    }
    fm->num_clusters = need;
    return 0;
}

uint32_t file_map_get_page(struct file_mapping *fm, uint32_t page_idx) {
    if (!fm || page_idx >= fm->num_pages) return 0;

    if (fm->pages[page_idx]) {
        return fm->pages[page_idx];
    }

    /* 缺页：分配物理页并从磁盘读取 */
    uint32_t phys = pmm_alloc_page();
    if (!phys) return 0;
    memset(PHYS_TO_VIRT(phys), 0, 4096);

    uint32_t offset = page_idx * 4096;
    uint32_t read_sz = 4096;
    if (offset + read_sz > fm->file_size) {
        read_sz = fm->file_size - offset;
    }

    if (read_sz > 0) {
        struct fat32_volume *fvol = (struct fat32_volume*)fm->vol->fs_private;
        struct fat32_file temp_f = {0};
        temp_f.first_cluster = fm->first_cluster;
        temp_f.file_size = fm->file_size;

        /* 簇表就绪时直接定位到本页所在簇，避免从文件头遍历 FAT。 */
        if (ensure_cluster_map(fm, fvol) == 0) {
            uint32_t cluster_size = fvol->bpb.sectors_per_cluster *
                                    fvol->bpb.bytes_per_sector;
            uint32_t ci = offset / cluster_size;
            uint32_t skip = offset % cluster_size;
            if (ci < fm->num_clusters) {
                temp_f.first_cluster = fm->clusters[ci];
                temp_f.file_size = skip + read_sz;
                offset = skip;
            }
        }

        fat32_read_file(fvol, &temp_f, (uint8_t*)PHYS_TO_VIRT(phys),
                        offset, read_sz);
    }

    fm->pages[page_idx] = phys;
    return phys;
}