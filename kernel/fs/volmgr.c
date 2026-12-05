#include <volmgr.h>
#include <volume.h>
#include <blockdev.h>
#include <partition.h>
#include <fat32.h>
#include <ata.h>
#include <printf.h>
#include <errno.h>
#include <string.h>
#include <stdint.h>

static struct volume *volume_at(uint32_t blockdev_id, void *priv,
                                uint32_t start_lba) {
    struct volume *list[VOL_MAX];
    int n = volume_list(list, VOL_MAX);
    for (int i = 0; i < n; i++) {
        if (list[i]->start_lba != start_lba) continue;
        if (list[i]->blockdev_id == blockdev_id) return list[i];
        /* ata_rescan 会重建 blockdev id；用底层设备指针保持已有卷身份。 */
        if (list[i]->fs_type == VOL_FS_FAT32 && list[i]->fs_private) {
            struct fat32_volume *fv =
                (struct fat32_volume*)list[i]->fs_private;
            if ((void*)fv->dev == priv) return list[i];
        }
    }
    return NULL;
}

static int next_volume_name(char *out) {
    for (char c = 'A'; c <= 'Z'; c++) {
        char name[2] = { c, '\0' };
        if (!volume_lookup(name)) {
            out[0] = c;
            out[1] = '\0';
            return 1;
        }
    }
    return 0;
}

int volmgr_poll(void) {
    struct blockdev *bds[BLOCKDEV_MAX];
    int n = blockdev_list(bds, BLOCKDEV_MAX);
    int mounted = 0;

    for (int i = 0; i < n; i++) {
        struct blockdev *bd = bds[i];
        if (!bd || !bd->priv) continue;

        const struct ata_device *dev = (const struct ata_device*)bd->priv;
        struct partition_info parts[PART_MAX];
        int np = partition_probe(dev, parts, PART_MAX);

        for (int p = 0; p < np; p++) {
            if (volume_at(bd->id, bd->priv, parts[p].start_lba)) continue;

            struct fat32_volume *vol = fat32_mount(dev, parts[p].start_lba);
            if (!vol) continue;

            struct volume_identity id;
            memset(&id, 0, sizeof(id));
            fat32_volume_identity(vol, &id);
            id.partition_start_lba = parts[p].start_lba;
            id.partition_sectors = parts[p].sector_count;
            memcpy(id.partition_guid, parts[p].part_guid, 16);
            memcpy(id.disk_guid, parts[p].disk_guid, 16);
            id.disk_signature = parts[p].disk_signature;
            id.is_gpt = (parts[p].scheme == PART_SCHEME_GPT);

            char name[VOL_NAME_LEN];
            if (!next_volume_name(name)) {
                kprintf("[VOLMGR] no free volume name for bd=%u lba=%u\n",
                        bd->id, parts[p].start_lba);
                continue;
            }
            int r = volume_register_ex(name, VOL_FS_FAT32,
                                       parts[p].start_lba,
                                       parts[p].sector_count, vol, &id);
            if (r != OK) {
                kprintf("[VOLMGR] register %s failed: %d\n", name, r);
                continue;
            }
            struct volume *v = volume_lookup(name);
            if (v) v->blockdev_id = bd->id;
            kprintf("[VOLMGR] mounted hotplug volume '%s' bd=%u lba=%u\n",
                    name, bd->id, parts[p].start_lba);
            mounted++;
        }
    }
    return mounted;
}

int volmgr_remove_block(struct blockdev *bd) {
    if (!bd) return EINVAL;
    struct volume *list[VOL_MAX];
    int n = volume_list(list, VOL_MAX);
    int result = OK;
    for (int i = 0; i < n; i++) {
        struct volume *v = list[i];
        if (v->blockdev_id != bd->id) continue;
        if (strcmp(v->name, "SYS") == 0) {
            kprintf("[VOLMGR] refusing to remove SYS on bd=%u\n", bd->id);
            result = EBUSY;
            continue;
        }
        kprintf("[VOLMGR] unmount '%s' bd=%u lba=%u\n",
                v->name, bd->id, v->start_lba);
        volume_unregister(v);
    }
    return result;
}
