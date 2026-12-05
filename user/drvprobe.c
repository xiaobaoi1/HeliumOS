#include "syscall.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"

/* 示例用户态驱动：DEVMGR 在 block 设备 ADD 事件时启动。
 * 它只读取块设备信息和一个扇区，证明驱动启动与 block ABI 可用。 */
int main(int argc, char **argv) {
    unsigned int id = 0, block = 0;
    const char *name = "?";
    for (int i = 1; i + 1 < argc; i += 2) {
        if (strcmp(argv[i], "--id") == 0) id = (unsigned int)atoi(argv[i + 1]);
        else if (strcmp(argv[i], "--block") == 0) block = (unsigned int)atoi(argv[i + 1]);
        else if (strcmp(argv[i], "--name") == 0) name = argv[i + 1];
    }

    dprintf(2, "drvprobe: start name=%s id=%u block=%u\n",
            name, id, block);
    if (block) {
        struct block_info bi;
        memset(&bi, 0, sizeof(bi));
        int r = block_info(block, &bi);
        dprintf(2, "drvprobe: block_info=%d id=%u sector=%u count=%u name=%s\n",
                r, bi.id, bi.sector_size, (unsigned int)bi.sector_count, bi.name);
        if (r == 0) {
            unsigned char sector[512];
            r = block_read(block, 0, 1, sector);
            dprintf(2, "drvprobe: block_read=%d magic=%02x%02x\n",
                    r, sector[0], sector[1]);
        }
    }
    dprintf(2, "drvprobe: done\n");
    return 0;
}
