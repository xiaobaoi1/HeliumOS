#include <screen.h>
#include <serial.h>
#include <pmm.h>
#include <vmm.h>
#include <gdt.h>
#include <tss.h>
#include <idt.h>
#include <task.h>
#include <ata.h>
#include <audio.h>
#include <fat32.h>
#include <elf.h>
#include <printf.h>
#include <stdint.h>
#include <stddef.h>
#include <heap.h>
#include <path.h>
#include <errno.h>
#include <device.h>
#include <keyboard.h>
#include <ipc.h>
#include <rtc.h>
#include <random.h>
#include <vfs.h>
#include <acpi.h>
#include <pci.h>
#include <partition.h>
#include <panic.h>
#include <irq.h>
#include <vma.h>
#include <shm.h>
#include <net.h>
#include <rtl8139.h>
#include "graphic/graphic.h"
#include <net_proto.h>
#include <io.h>
#include <net_sock.h>
#include <tcp.h>
#include <virtio_gpu.h>
#include <kmap.h>
#include <fb.h>
#include <mouse.h>
#include <input.h>
#include <pty.h>
#include <e1000.h>
#include <tty.h>
#include <file_map.h>
#include <font.h>
#include <blockdev.h>
#include <devtree.h>
#include <workqueue.h>
#include <bcache.h>
#include <string.h>


/* ---------- 内部辅助：从一个 ELF 路径创建进程 ---------- */

static struct task *create_task_from_elf(struct fat32_volume *vol,
                                          const char *path,
                                          int envc, char *const envp[],
                                          uint8_t class_, uint32_t caps) {
    /* 1. 创建页目录 */
    uint32_t *pgd = vmm_create_process_page_directory();
    if (!pgd) {
        kprintf("[KERNEL] Failed to create page directory for %s\n", path);
        return NULL;
    }

    /* 2. 加载 ELF */
    uint32_t entry = load_elf_from_disk(vol, path, pgd);
    if (!entry) {
        kprintf("[KERNEL] Failed to load %s\n", path);
        /* 释放页目录？这里简化处理，暂不释放 */
        return NULL;
    }

    /* 3. 创建 PCB */
    struct task *task = task_create(entry, pgd, 0, NULL,
                                    envc, envp,
                                    SPAWN_FD_INHERIT,
                                    SPAWN_FD_INHERIT,
                                    SPAWN_FD_INHERIT,
                                    -1, -1, -1,
                                    -1, -1, -1,
                                    class_, caps, NULL, 0, NULL);

    if (!task) {
        kprintf("[KERNEL] Failed to create task for %s\n", path);
        return NULL;
    }

    if (task) {
        const char *img = path;
        for (const char *p = path; *p; p++)
            if (*p == '\\' || *p == '/') img = p + 1;
        strncpy(task->image, img, sizeof(task->image) - 1);
        task->image[sizeof(task->image) - 1] = '\0';
    }

    return task;
}

/* ---------- 创建用户态 /INIT（PID 1） ---------- */

void create_init_task(struct fat32_volume *vol) {
    struct fb_info *fb = fb_get();
    char env_w[32], env_h[32];
    snprintf(env_w, sizeof(env_w), "SCREEN_W=%u", fb ? fb->width : 1024);
    snprintf(env_h, sizeof(env_h), "SCREEN_H=%u", fb ? fb->height : 768);
    char *init_env[] = { env_w, env_h, NULL };

    struct task *task = create_task_from_elf(vol, "/SYSTEM/BIN/INIT", 2, init_env,
                                             CLASS_KERNEL, CAP_ALL);
    if (!task) {
        panic("cannot create init task");
    }
    kprintf("[KERNEL] INIT task created (pid=%d)\n", task->pid);
}

/* ---------- 创建 IDLE 进程 ---------- */

void create_idle_task(struct fat32_volume *vol) {
    struct task *task = create_task_from_elf(vol, "/SYSTEM/BIN/IDLE", 0, NULL,
                                             CLASS_KERNEL, 0);
    if (!task) {
        panic("cannot create idle task");
    }

    /* IDLE 的任务：尽量少占 CPU
     * - time_slice 设为 1，让它很快被抢占
     * - 用户程序内部用 pause 指令空转
     */
    task->time_slice = 1;

    kprintf("[KERNEL] IDLE task created (pid=%d)\n", task->pid);
}

void create_wm_task(struct fat32_volume *vol) {
    struct task *task = create_task_from_elf(vol, "/WM", 0, NULL, CLASS_KERNEL, CAP_ALL);
    if (!task) {
        panic("cannot create wm task");
    }
    kprintf("[KERNEL] WM task created (pid=%d)\n", task->pid);
}

void create_dhcp_task(struct fat32_volume *vol) {
    struct task *dhcp_task = create_task_from_elf(
        vol, "/DHCPCLIENT", 0, NULL, CLASS_USER, 0);
    if (dhcp_task) {
        kprintf("[DHCP] client task created (pid=%d)\n", dhcp_task->pid);
    } else {
        kprintf("[DHCP] failed to create client task\n");
    }
}

void create_desktop_task(struct fat32_volume *vol) {
    struct fb_info *fb = fb_get();
    char env_w[32], env_h[32];
    snprintf(env_w, sizeof(env_w), "SCREEN_W=%u", fb ? fb->width : 1024);
    snprintf(env_h, sizeof(env_h), "SCREEN_H=%u", fb ? fb->height : 768);
    char *desk_env[] = { env_w, env_h, NULL };
    struct task *desk = create_task_from_elf(
        vol, "/DESKTOP", 2, desk_env, CLASS_USER, 0);
    if (desk) {
        kprintf("[DESKTOP] task created (pid=%d)\n", desk->pid);
    } else {
        kprintf("[DESKTOP] failed to create\n");
    }
}



static int label_eq(const char *a, const char *b) {
    while (*a && *b) {
        char ca = (*a >= 'a' && *a <= 'z') ? *a - 32 : *a;
        char cb = (*b >= 'a' && *b <= 'z') ? *b - 32 : *b;
        if (ca != cb) return 0;
        a++; b++;
    }
    return *a == '\0' && *b == '\0';
}

static int sys_marker_ok(struct fat32_volume *vol) {
    struct fat32_file marker;
    if (!vol) return 0;
    if (fat32_open_file(vol, "/SYSTEM/VERSION", &marker) != OK) return 0;
    uint8_t magic[8];
    if (fat32_read_file(vol, &marker, magic, 0, sizeof(magic)) <
        (int)sizeof(magic))
        return 0;
    if (memcmp(magic, "HELIUMOS", 8) != 0) return 0;
    struct fat32_file init;
    return fat32_open_file(vol, "/SYSTEM/BIN/INIT", &init) == OK;
}

#define SYS_CAND_MAX 8
struct sys_candidate {
    struct fat32_volume *vol;
    struct partition_info part;
    struct volume_identity id;
    int marker;
};

void kmain(uint32_t magic, uint32_t addr) {
    (void)magic;
    dev_init();
    irq_init();
    serial_init();
    screen_init();
    tty_init();
    ipc_init();
    input_init();
    pty_init();
    blockdev_init();
    devtree_init();

    kprintf("========================================\n");
    kprintf(" HeliumOS Kernel Started (Higher-Half 2G/2G)\n");
    kprintf("========================================\n");

    pmm_init(addr);
    heap_init();
    vma_init();
    shm_init();
    file_map_init();
    gdt_init();
    tss_init();
    vmm_init();
    kmap_init();
    idt_init();
    rtc_init();
    random_init();
    acpi_init(addr);
    fb_init(addr);

    volume_init();
    fs_init();
    bcache_init();
    vfs_init();

    keyboard_init();
    serial_register_dev();

    pci_init();
    graphic_init();
    virtio_gpu_init();       /* 优先使用 virtio-gpu 扫描输出 */
    audio_init();
    ata_init();
    devtree_poll();          /* 记录初始 blockdev 树状态 */
    net_init();

    /* 优先 e1000（VMware / 现代 QEMU），失败再试 rtl8139（QEMU 默认） */
    e1000_init();
    if (!net_get("eth0")) {
        rtl8139_init();
    }

    net_proto_init();
    net_sock_init();
    tcp_init();

    /* 枚举所有块设备分区（MBR/GPT），先建立 FAT32 候选，
     * 再用 SYSTEM/VERSION + SYSTEM/BIN/INIT 识别 SYS。
     * 不再把“第一个 FAT32 分区”当作 SYS。 */
    struct sys_candidate candidates[SYS_CAND_MAX];
    int candidate_count = 0;

    for (int d = 0; d < ata_device_count(); d++) {
        const struct ata_device *dev = ata_get_device(d);
        if (!dev) continue;

        struct partition_info parts[PART_MAX];
        int np = partition_probe(dev, parts, PART_MAX);
        if (np == 0) {
            kprintf("[SYS] device %d: no MBR/GPT partition table\n", d);
            continue;
        }

        for (int i = 0; i < np; i++) {
            struct fat32_volume *vol = fat32_mount(dev, parts[i].start_lba);
            if (!vol) continue;

            if (candidate_count >= SYS_CAND_MAX) {
                kprintf("[SYS] too many FAT32 candidates; ignoring disk %d lba %u\n",
                        d, parts[i].start_lba);
                continue;
            }

            struct sys_candidate *c = &candidates[candidate_count];
            memset(c, 0, sizeof(*c));
            c->vol = vol;
            c->part = parts[i];
            fat32_volume_identity(vol, &c->id);
            c->id.partition_start_lba = parts[i].start_lba;
            c->id.partition_sectors = parts[i].sector_count;
            memcpy(c->id.partition_guid, parts[i].part_guid, 16);
            memcpy(c->id.disk_guid, parts[i].disk_guid, 16);
            c->id.disk_signature = parts[i].disk_signature;
            c->id.is_gpt = (parts[i].scheme == PART_SCHEME_GPT);
            c->marker = sys_marker_ok(vol);
            candidate_count++;

            kprintf("[SYS] candidate disk=%d scheme=%s lba=%u sectors=%u "
                    "serial=%08x label='%s' marker=%d\n",
                    d, c->id.is_gpt ? "GPT" : "MBR",
                    parts[i].start_lba, parts[i].sector_count,
                    c->id.fat_serial, c->id.label, c->marker);
        }
    }

    int sys_index = -1;
    int marker_count = 0;
    int first_marker = -1;
    int preferred = -1;
    for (int i = 0; i < candidate_count; i++) {
        if (!candidates[i].marker) continue;
        marker_count++;
        if (first_marker < 0) first_marker = i;
        if (label_eq(candidates[i].id.label, "HELIUMOS")) {
            if (preferred < 0) preferred = i;
        }
    }

    if (marker_count == 0) {
        panic("no HeliumOS SYS volume: missing SYSTEM/VERSION or SYSTEM/BIN/INIT");
    }
    if (marker_count > 1) {
        kprintf("[SYS] ambiguous: %d volumes carry HeliumOS marker\n",
                marker_count);
        if (preferred >= 0) {
            kprintf("[SYS] using HELIUMOS label candidate\n");
            sys_index = preferred;
        } else {
            panic("ambiguous SYS volume; set a unique HELIUMOS label");
        }
    } else {
        sys_index = first_marker;
    }

    struct fat32_volume *sys_vol = candidates[sys_index].vol;
    int mounted = 0;
    for (int i = 0; i < candidate_count; i++) {
        char name[VOL_NAME_LEN];
        if (i == sys_index) {
            name[0] = 'S'; name[1] = 'Y'; name[2] = 'S'; name[3] = '\0';
        } else if (mounted < 26) {
            name[0] = (char)('A' + mounted);
            name[1] = '\0';
        } else {
            continue;
        }

        int vr = volume_register_ex(name, VOL_FS_FAT32,
                                   candidates[i].part.start_lba,
                                   candidates[i].part.sector_count,
                                   candidates[i].vol, &candidates[i].id);
        if (vr != OK) {
            kprintf("[SYS] volume_register('%s') failed: %d\n", name, vr);
            continue;
        }
        struct blockdev *bd = blockdev_get_by_priv((void*)candidates[i].vol->dev);
        struct volume *rv = volume_lookup(name);
        if (bd && rv) rv->blockdev_id = bd->id;
        mounted++;
    }

    struct volume *sys_reg = volume_lookup("SYS");
    if (!sys_reg) panic("SYS volume registration failed");
    volume_set_default(sys_reg);
    kprintf("[SYS] selected '%s' serial=%08x label='%s' lba=%u\n",
            sys_reg->name, sys_reg->identity.fat_serial,
            sys_reg->identity.label, sys_reg->start_lba);
    
    font_init(sys_vol);

    mouse_init();

    /* PID 1 是用户态 init；WM/DESKTOP/DHCP/SHELL 由 init 启动。 */
    create_init_task(sys_vol);
    create_idle_task(sys_vol);

    /* 内核工作队列 / 写回 flusher。 */
    workqueue_start();
    bcache_start();

    kprintf("[KERNEL] Processes created. Starting scheduler...\n");

    // kprintf("[TEST] size of task: %d\n", sizeof(struct task));

    /* 构造 ICMP echo request 到网关 10.0.2.2 */

    kprintf("[TASK] sizeof(task)=%d\n", sizeof(struct task));
    if(sizeof(struct task) > PAGE_SIZE){
        panic("size of task (%u) bigger than PAGE_SIZE(4096)", sizeof(struct task));
    }
    

    scheduler_start();

    while (1) __asm__("hlt");
}