#ifndef PARTITION_H
#define PARTITION_H

#include <stdint.h>
#include <ata.h>

#define MBR_MAX_PRIMARY 4
#define PART_MAX        16

#define PART_SCHEME_MBR 0
#define PART_SCHEME_GPT 1

struct mbr_partition {
    uint8_t  bootable;
    uint8_t  type;           /* MBR 分区类型字节，0x0B/0x0C = FAT32 */
    uint32_t start_lba;
    uint32_t sector_count;
};

struct partition_info {
    uint8_t  scheme;          /* PART_SCHEME_* */
    uint8_t  bootable;
    uint8_t  type;            /* MBR type 或 GPT type GUID 首字节 */
    uint8_t  reserved;
    uint32_t start_lba;
    uint32_t sector_count;
    uint32_t disk_signature;  /* MBR disk signature；GPT 为 0 */
    uint8_t  disk_guid[16];   /* GPT disk GUID */
    uint8_t  part_guid[16];   /* GPT partition unique GUID */
    uint8_t  part_type_guid[16];
};

/* MBR + GPT 探测。返回分区数（0 表示无法识别分区表）。 */
int partition_probe(const struct ata_device *dev,
                    struct partition_info *out, int max);

/* 兼容旧调用：只返回 MBR 视图。 */
int mbr_parse(const struct ata_device *dev,
              struct mbr_partition *out, int max);

#endif