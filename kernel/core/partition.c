#include <partition.h>
#include <ata.h>
#include <printf.h>
#include <string.h>
#include <stdint.h>

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t le64(const uint8_t *p) {
    return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
}

static int mbr_entries(const uint8_t *sector, struct partition_info *out,
                       int max, uint32_t disk_signature, int bootable_only) {
    int n = 0;
    for (int i = 0; i < MBR_MAX_PRIMARY && n < max; i++) {
        const uint8_t *entry = &sector[446 + i * 16];
        uint8_t type = entry[4];
        if (type == 0) continue;

        uint32_t start_lba = le32(entry + 8);
        uint32_t sector_count = le32(entry + 12);
        if (start_lba == 0 || sector_count == 0) continue;
        if (bootable_only && entry[0] != 0x80) continue;

        memset(&out[n], 0, sizeof(out[n]));
        out[n].scheme = PART_SCHEME_MBR;
        out[n].bootable = entry[0];
        out[n].type = type;
        out[n].start_lba = start_lba;
        out[n].sector_count = sector_count;
        out[n].disk_signature = disk_signature;
        n++;
    }
    return n;
}

static int gpt_entries(const struct ata_device *dev, const uint8_t *mbr,
                       struct partition_info *out, int max) {
    uint8_t hdr[512];
    if (ata_read_sector(dev, 1, hdr) < 0) return 0;
    if (memcmp(hdr, "EFI PART", 8) != 0) return 0;

    uint32_t header_size = le32(hdr + 12);
    uint64_t entries_lba = le64(hdr + 72);
    uint32_t entries_count = le32(hdr + 80);
    uint32_t entry_size = le32(hdr + 84);
    if (header_size < 92 || entry_size < 128 || entry_size > 512 ||
        entries_count == 0 || entries_lba > 0xFFFFFFFFull)
        return 0;

    uint8_t disk_guid[16];
    memcpy(disk_guid, hdr + 56, 16);

    int n = 0;
    uint8_t sector[512];
    uint32_t entries_per_sector = 512 / entry_size;
    if (entries_per_sector == 0) return 0;

    for (uint32_t i = 0; i < entries_count && n < max; i++) {
        uint32_t sector_index = i / entries_per_sector;
        uint32_t index_in_sector = i % entries_per_sector;
        uint32_t lba = (uint32_t)entries_lba + sector_index;
        if (ata_read_sector(dev, lba, sector) < 0) break;

        const uint8_t *e = sector + index_in_sector * entry_size;
        uint8_t type_guid[16];
        memcpy(type_guid, e, 16);
        int nonzero = 0;
        for (int k = 0; k < 16; k++)
            if (type_guid[k]) { nonzero = 1; break; }
        if (!nonzero) continue;

        uint64_t first = le64(e + 32);
        uint64_t last = le64(e + 40);
        if (first == 0 || last < first || first > 0xFFFFFFFFull)
            continue;
        uint64_t count = last - first + 1;
        if (count > 0xFFFFFFFFull) count = 0xFFFFFFFFull;

        memset(&out[n], 0, sizeof(out[n]));
        out[n].scheme = PART_SCHEME_GPT;
        out[n].bootable = 0;
        out[n].type = type_guid[0];
        memcpy(out[n].part_type_guid, type_guid, 16);
        memcpy(out[n].part_guid, e + 16, 16);
        memcpy(out[n].disk_guid, disk_guid, 16);
        out[n].start_lba = (uint32_t)first;
        out[n].sector_count = (uint32_t)count;
        /* 保留 MBR 的 bootable 标记（保护性 MBR 通常为 0）。 */
        if (mbr && mbr[446] == 0x80) out[n].bootable = 0x80;
        n++;
    }
    return n;
}

int partition_probe(const struct ata_device *dev,
                    struct partition_info *out, int max) {
    if (!dev || !out || max <= 0) return 0;

    uint8_t sector[512];
    if (ata_read_sector(dev, 0, sector) < 0) return 0;
    if (sector[510] != 0x55 || sector[511] != 0xAA) return 0;

    uint32_t disk_signature = le32(sector + 440);

    /* 保护性 MBR：type 0xEE，转 GPT。 */
    int has_protective = 0;
    for (int i = 0; i < MBR_MAX_PRIMARY; i++) {
        if (sector[446 + i * 16 + 4] == 0xEE) {
            has_protective = 1;
            break;
        }
    }
    if (has_protective) {
        int n = gpt_entries(dev, sector, out, max);
        if (n > 0) return n;
    }

    return mbr_entries(sector, out, max, disk_signature, 0);
}

int mbr_parse(const struct ata_device *dev,
              struct mbr_partition *out, int max) {
    if (!dev || !out || max <= 0) return 0;
    struct partition_info parts[PART_MAX];
    int n = partition_probe(dev, parts, PART_MAX);
    if (n > max) n = max;
    for (int i = 0; i < n; i++) {
        out[i].bootable = parts[i].bootable;
        out[i].type = parts[i].type;
        out[i].start_lba = parts[i].start_lba;
        out[i].sector_count = parts[i].sector_count;
    }
    return n;
}