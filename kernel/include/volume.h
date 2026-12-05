#ifndef VOLUME_H
#define VOLUME_H

#include <stdint.h>

#define VOL_NAME_LEN    8      /* 卷名最长 7 字符 + '\0' */
#define VOL_MAX         8      /* 最多 8 个卷 */
#define VOL_LABEL_LEN   12     /* FAT 卷标 11 字节 + '\0' */

/* 文件系统类型 */
#define VOL_FS_NONE     0
#define VOL_FS_FAT32    1
#define VOL_FS_RAMFS    2      /* 预留 */
#define VOL_FS_ISO9660  3      /* 预留 */

/*
 * 卷身份用于稳定识别 SYS。FAT serial 单独不保证全局唯一，
 * 因此同时记录分区表身份和分区起始位置。
 */
struct volume_identity {
    uint32_t fat_serial;          /* FAT32 BPB volume_id */
    char     label[VOL_LABEL_LEN];
    uint32_t disk_signature;      /* MBR disk signature */
    uint8_t  disk_guid[16];       /* GPT disk GUID，MBR 时全 0 */
    uint8_t  partition_guid[16];  /* GPT partition unique GUID */
    uint32_t partition_start_lba;
    uint32_t partition_sectors;
    uint8_t  is_gpt;
};

struct volume {
    char     name[VOL_NAME_LEN];  /* "SYS", "DATA", "TMP" */
    uint8_t  used;
    uint8_t  fs_type;             /* VOL_FS_* */
    uint32_t start_lba;           /* 分区起始 LBA */
    uint32_t sector_count;        /* 分区扇区数 */
    uint32_t blockdev_id;         /* 所属 blockdev，0 = 无 */
    struct volume_identity identity;
    void    *fs_private;          /* 具体文件系统的上下文（FAT32 BPB 等） */
};

/* 目录项（所有文件系统通用） */
#define DIRENT_NAME_MAX  256
struct dirent {
    char     name[DIRENT_NAME_MAX];
    uint8_t  attributes;
    uint8_t  reserved[3];
    uint32_t size;
    uint16_t mod_date;   /* FAT32 原始格式 */
    uint16_t mod_time;
    uint32_t pad;        /* 保持 4 字节对齐 */
};

/* 初始化卷子系统 */
void volume_init(void);

/* 注册一个卷，成功返回 0，失败返回负错误码 */
int volume_register(const char *name, uint8_t fs_type,
                    uint32_t start_lba, uint32_t sector_count,
                    void *fs_private);

/* 带卷身份注册；identity 可为 NULL。 */
int volume_register_ex(const char *name, uint8_t fs_type,
                       uint32_t start_lba, uint32_t sector_count,
                       void *fs_private,
                       const struct volume_identity *identity);

/* 按名字查找卷，失败返回 NULL */
struct volume *volume_lookup(const char *name);

/* 列出所有已注册的卷，返回实际数量 */
int volume_list(struct volume **out, int max);

/* 获取/设置默认卷（SYS:），失败返回 NULL */
struct volume *volume_get_default(void);
void volume_set_default(struct volume *vol);

/* 注销一个卷；用于设备移除。 */
int volume_unregister(struct volume *vol);

#endif