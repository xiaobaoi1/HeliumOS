/* virtio-gpu 2D 驱动（legacy + modern virtio-pci）。
 *
 * 目标：在 WSL/QEMU 中使用 `-vga virtio` / `-device virtio-vga` 时，
 * 由 virtio GPU 负责最终扫描输出。内核创建 1024x768 的 2D 资源，
 * 将后备内存作为 fb_info.phys 暴露给 WM；WM 合成所有窗口后调用
 * SYS_FB_FLUSH，驱动提交 TRANSFER_TO_HOST_2D + RESOURCE_FLUSH。
 * 未检测到 virtio-gpu 时返回失败，继续使用 bootloader 的 VBE framebuffer。
 */
#include <virtio_gpu.h>
#include <pci.h>
#include <io.h>
#include <irq.h>
#include <errno.h>
#include <pmm.h>
#include <kmap.h>
#include <fb.h>
#include <printf.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>

#define VIRTIO_VENDOR        0x1AF4
#define VIRTIO_DEV_GPU       0x1010
#define VIRTIO_DEV_GPU_MOD   0x1050
#define VIRTIO_DEV_VGA       0x1110

#define VGPU_W   1920
#define VGPU_H   1080
#define VGPU_PITCH (VGPU_W * 4)
#define VGPU_BYTES (VGPU_PITCH * VGPU_H)
#define VGPU_RESOURCE_ID 1

/* legacy virtio-pci 寄存器 */
#define VIO_HOST_FEATURES  0x00
#define VIO_GUEST_FEATURES 0x04
#define VIO_QUEUE_PFN      0x08
#define VIO_QUEUE_SIZE     0x0C
#define VIO_QUEUE_SELECT   0x0E
#define VIO_QUEUE_NOTIFY   0x10
#define VIO_STATUS         0x12
#define VIO_ISR_STATUS     0x13
#define VIO_DEVICE_CONFIG  0x14
#define VIO_GPU_SCANOUTS   0x08

/* modern virtio-pci common config */
#define VCM_DEV_FEATURE_SEL  0x00
#define VCM_DEV_FEATURE      0x04
#define VCM_DRV_FEATURE_SEL  0x08
#define VCM_DRV_FEATURE      0x0C
#define VCM_DEV_STATUS       0x14
#define VCM_QUEUE_SELECT     0x16
#define VCM_QUEUE_SIZE       0x18
#define VCM_QUEUE_ENABLE     0x1C
#define VCM_QUEUE_NOTIFY_OFF 0x1E
#define VCM_QUEUE_DESC       0x20
#define VCM_QUEUE_DRIVER     0x28
#define VCM_QUEUE_DEVICE     0x30

#define VIRTIO_STATUS_ACK        1
#define VIRTIO_STATUS_DRIVER     2
#define VIRTIO_STATUS_DRIVER_OK  4
#define VIRTIO_STATUS_FEATURES_OK 8

#define VIRTQ_DESC_F_NEXT  1
#define VIRTQ_DESC_F_WRITE 2
#define VIRTIO_F_VERSION_1 32

#define VGPU_CMD_RESOURCE_CREATE_2D   0x0101
#define VGPU_CMD_SET_SCANOUT          0x0103
#define VGPU_CMD_RESOURCE_FLUSH       0x0104
#define VGPU_CMD_TRANSFER_TO_HOST_2D  0x0105
#define VGPU_CMD_RESOURCE_ATTACH_BACKING 0x0106

#define VGPU_RESP_OK_NODATA 0x1100
#define VGPU_RESP_ERR_UNSPEC 0x1200
#define VGPU_FORMAT_B8G8R8X8 2

struct vg_hdr {
    uint32_t type;
    uint32_t flags;
    uint64_t fence;
    uint32_t ctx_id;
    uint32_t padding;
} __attribute__((packed));

struct vg_rect {
    uint32_t x, y, w, h;
} __attribute__((packed));

struct vg_create2d {
    struct vg_hdr hdr;
    uint32_t resource_id;
    uint32_t format;
    uint32_t width;
    uint32_t height;
} __attribute__((packed));

struct vg_attach {
    struct vg_hdr hdr;
    uint32_t resource_id;
    uint32_t nr_entries;
    uint64_t addr;
    uint32_t length;
    uint32_t padding;
} __attribute__((packed));

struct vg_set_scanout {
    struct vg_hdr hdr;
    struct vg_rect rect;
    uint32_t scanout_id;
    uint32_t resource_id;
} __attribute__((packed));

struct vg_transfer {
    struct vg_hdr hdr;
    struct vg_rect rect;
    uint64_t offset;
    uint32_t resource_id;
    uint32_t padding;
} __attribute__((packed));

struct vg_flush {
    struct vg_hdr hdr;
    struct vg_rect rect;
    uint32_t resource_id;
    uint32_t padding;
} __attribute__((packed));

struct vq_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed));

struct vq_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[256];
} __attribute__((packed));

struct vq_used_elem {
    uint32_t id;
    uint32_t len;
} __attribute__((packed));

struct vq_used {
    uint16_t flags;
    uint16_t idx;
    struct vq_used_elem ring[256];
} __attribute__((packed));

static int      g_active;
static int      g_modern;
static uint16_t g_io;
static uint16_t g_qsize;
static struct vq_desc  *g_desc;
static struct vq_avail *g_avail;
static struct vq_used  *g_used;
static uint16_t g_avail_idx;
static uint16_t g_used_idx;
static uint32_t g_cmd_phys, g_resp_phys;
static void    *g_cmd;
static void    *g_resp;
static uint32_t g_fb_phys;
static uint32_t *g_fb_virt;

static volatile uint8_t *g_common;
static volatile uint8_t *g_notify;
static volatile uint8_t *g_devcfg;
static volatile uint8_t *g_isr;
static uint32_t g_notify_mult;
static uint16_t g_notify_off;

/* PCI 共享 IRQ 要求每个设备都确认自己的中断；virtio-gpu 数据面
 * 目前轮询 virtqueue，但必须读 ISR status 清除挂起中断，否则与
 * AHCI 共用 IRQ 线时会形成中断风暴。 */
static void virtio_gpu_irq(void) {
    if (g_modern) {
        if (g_isr) (void)*g_isr;
    } else if (g_io) {
        (void)inb(g_io + VIO_ISR_STATUS);
    }
}

static void vg_delay(void) {
    for (volatile int i = 0; i < 10000; i++) { }
}

static uint8_t cfg8(const struct pci_device *d, uint8_t off) {
    uint32_t v = pci_read_config(d->bus, d->slot, d->func, off & 0xFC);
    return (uint8_t)(v >> ((off & 3) * 8));
}

static uint16_t cfg16(const struct pci_device *d, uint8_t off) {
    uint32_t v = pci_read_config(d->bus, d->slot, d->func, off & 0xFC);
    return (uint16_t)(v >> ((off & 2) * 8));
}

static uint32_t cfg32(const struct pci_device *d, uint8_t off) {
    return pci_read_config(d->bus, d->slot, d->func, off & 0xFC);
}

static void vg_notify(void) {
    if (g_modern) {
        volatile uint16_t *n = (volatile uint16_t *)(g_notify +
            (uint32_t)g_notify_off * g_notify_mult);
        *n = 0;
    } else {
        outw(g_io + VIO_QUEUE_NOTIFY, 0);
    }
}

static int vg_submit(const void *cmd, uint32_t cmd_len) {
    if (!g_active) return -1;

    memcpy(g_cmd, cmd, cmd_len);
    memset(g_resp, 0, 64);

    g_desc[0].addr  = g_cmd_phys;
    g_desc[0].len   = cmd_len;
    g_desc[0].flags = VIRTQ_DESC_F_NEXT;
    g_desc[0].next  = 1;
    g_desc[1].addr  = g_resp_phys;
    g_desc[1].len   = 64;
    g_desc[1].flags = VIRTQ_DESC_F_WRITE;
    g_desc[1].next  = 0;

    g_avail->ring[g_avail_idx % g_qsize] = 0;
    __sync_synchronize();
    g_avail_idx++;
    g_avail->idx = g_avail_idx;
    __sync_synchronize();

    vg_notify();

    for (volatile uint32_t spin = 0; spin < 20000000u; spin++) {
        if (g_used->idx != g_used_idx) break;
    }
    __sync_synchronize();
    if (g_used->idx == g_used_idx) {
        kprintf("[VGPU] command 0x%x timeout\n",
                ((const struct vg_hdr *)cmd)->type);
        return -1;
    }
    g_used_idx = g_used->idx;

    uint32_t type = *(volatile uint32_t *)g_resp;
    if (type == VGPU_RESP_OK_NODATA) return 0;
    kprintf("[VGPU] command 0x%x response 0x%x\n",
            ((const struct vg_hdr *)cmd)->type, type);
    return -1;
}

static void vg_cmd_hdr(struct vg_hdr *h, uint32_t type) {
    memset(h, 0, sizeof(*h));
    h->type = type;
}

static int vg_create_resource(void) {
    struct vg_create2d c;
    vg_cmd_hdr(&c.hdr, VGPU_CMD_RESOURCE_CREATE_2D);
    c.resource_id = VGPU_RESOURCE_ID;
    c.format = VGPU_FORMAT_B8G8R8X8;
    c.width = VGPU_W;
    c.height = VGPU_H;
    if (vg_submit(&c, sizeof(c)) < 0) return -1;

    struct vg_attach a;
    memset(&a, 0, sizeof(a));
    vg_cmd_hdr(&a.hdr, VGPU_CMD_RESOURCE_ATTACH_BACKING);
    a.resource_id = VGPU_RESOURCE_ID;
    a.nr_entries = 1;
    a.addr = g_fb_phys;
    a.length = VGPU_BYTES;
    if (vg_submit(&a, sizeof(a)) < 0) return -1;

    struct vg_set_scanout s;
    vg_cmd_hdr(&s.hdr, VGPU_CMD_SET_SCANOUT);
    s.rect.x = 0; s.rect.y = 0; s.rect.w = VGPU_W; s.rect.h = VGPU_H;
    s.scanout_id = 0;
    s.resource_id = VGPU_RESOURCE_ID;
    if (vg_submit(&s, sizeof(s)) < 0) return -1;
    return 0;
}

static int vg_legacy_queue(uint16_t io) {
    outw(io + VIO_QUEUE_SELECT, 0);
    g_qsize = inw(io + VIO_QUEUE_SIZE);
    if (g_qsize == 0 || g_qsize > 256) return -1;

    uint32_t bytes = 4096 + 6 + 8 * (uint32_t)g_qsize;
    uint32_t pages = (bytes + 0xFFF) / 0x1000;
    uint32_t phys = pmm_alloc_pages(pages);
    if (!phys) return -1;
    void *vq = kmap(phys, pages * 0x1000);
    if (!vq) return -1;
    memset(vq, 0, pages * 0x1000);

    g_desc  = (struct vq_desc *)vq;
    g_avail = (struct vq_avail *)((uint8_t *)vq + 16 * g_qsize);
    g_used  = (struct vq_used *)((uint8_t *)vq + 4096);
    g_avail_idx = 0;
    g_used_idx = 0;
    outl(io + VIO_QUEUE_PFN, phys >> 12);
    return 0;
}

static int vg_modern_queue(void) {
    *(volatile uint16_t *)(g_common + VCM_QUEUE_SELECT) = 0;
    g_qsize = *(volatile uint16_t *)(g_common + VCM_QUEUE_SIZE);
    if (g_qsize == 0 || g_qsize > 256) return -1;

    uint32_t desc_pages = (16u * g_qsize + 0xFFF) / 0x1000;
    uint32_t desc_phys = pmm_alloc_pages(desc_pages);
    uint32_t avail_phys = pmm_alloc_page();
    uint32_t used_phys = pmm_alloc_page();
    if (!desc_phys || !avail_phys || !used_phys) return -1;

    g_desc = (struct vq_desc *)kmap(desc_phys, desc_pages * 0x1000);
    g_avail = (struct vq_avail *)kmap(avail_phys, 0x1000);
    g_used = (struct vq_used *)kmap(used_phys, 0x1000);
    if (!g_desc || !g_avail || !g_used) return -1;
    memset(g_desc, 0, desc_pages * 0x1000);
    memset(g_avail, 0, 0x1000);
    memset(g_used, 0, 0x1000);
    g_avail_idx = 0;
    g_used_idx = 0;

    *(volatile uint32_t *)(g_common + VCM_QUEUE_DESC) = desc_phys;
    *(volatile uint32_t *)(g_common + VCM_QUEUE_DESC + 4) = 0;
    *(volatile uint32_t *)(g_common + VCM_QUEUE_DRIVER) = avail_phys;
    *(volatile uint32_t *)(g_common + VCM_QUEUE_DRIVER + 4) = 0;
    *(volatile uint32_t *)(g_common + VCM_QUEUE_DEVICE) = used_phys;
    *(volatile uint32_t *)(g_common + VCM_QUEUE_DEVICE + 4) = 0;
    g_notify_off = *(volatile uint16_t *)(g_common +
                                          VCM_QUEUE_NOTIFY_OFF);
    *(volatile uint16_t *)(g_common + VCM_QUEUE_ENABLE) = 1;
    return 0;
}

static uint32_t vg_bar_addr(const struct pci_device *d, int i) {
    uint32_t bar = d->bar[i];
    if (bar & 1) return 0;
    uint64_t addr = bar & ~0xFu;
    if ((bar & 0x6) == 0x4)
        addr |= (uint64_t)d->bar[i + 1] << 32;
    if (addr == 0 || addr > 0xFFFFFFFFull) return 0;
    return (uint32_t)addr;
}

struct vg_capinfo {
    int common_bar, notify_bar, dev_bar, isr_bar;
    uint32_t common_off, common_len;
    uint32_t notify_off, notify_len, notify_mult;
    uint32_t dev_off, dev_len;
    uint32_t isr_off, isr_len;
};

static int vg_parse_caps(const struct pci_device *d,
                         struct vg_capinfo *ci) {
    memset(ci, 0, sizeof(*ci));
    ci->common_bar = ci->notify_bar = ci->dev_bar = ci->isr_bar = -1;

    uint8_t ptr = cfg8(d, 0x34) & 0xFC;
    for (int guard = 0; ptr && guard < 32; guard++) {
        uint8_t id = cfg8(d, ptr);
        uint8_t next = cfg8(d, ptr + 1);
        uint8_t type = cfg8(d, ptr + 3);
        if (id == 0x09) {
            uint8_t bar = cfg8(d, ptr + 4);
            uint32_t off = cfg32(d, ptr + 8);
            uint32_t len = cfg32(d, ptr + 12);
            if (type == 1 && ci->common_bar < 0) {
                ci->common_bar = bar;
                ci->common_off = off;
                ci->common_len = len;
            } else if (type == 2 && ci->notify_bar < 0) {
                ci->notify_bar = bar;
                ci->notify_off = off;
                ci->notify_len = len;
                ci->notify_mult = cfg32(d, ptr + 16);
            } else if (type == 3 && ci->isr_bar < 0) {
                ci->isr_bar = bar;
                ci->isr_off = off;
                ci->isr_len = len;
            } else if (type == 4 && ci->dev_bar < 0) {
                ci->dev_bar = bar;
                ci->dev_off = off;
                ci->dev_len = len;
            }
        }
        ptr = next & 0xFC;
    }
    return (ci->common_bar >= 0 && ci->notify_bar >= 0 &&
            ci->dev_bar >= 0) ? 0 : -1;
}

static int vg_modern_init(const struct pci_device *d) {
    struct vg_capinfo ci;
    if (vg_parse_caps(d, &ci) < 0) {
        kprintf("[VGPU] modern capabilities missing\n");
        return -1;
    }

    uint32_t common_base = vg_bar_addr(d, ci.common_bar);
    uint32_t notify_base = vg_bar_addr(d, ci.notify_bar);
    uint32_t dev_base = vg_bar_addr(d, ci.dev_bar);
    if (!common_base || !notify_base || !dev_base) {
        kprintf("[VGPU] modern BAR unmappable\n");
        return -1;
    }
    g_common = (volatile uint8_t *)kmap(common_base, 0x4000);
    g_notify = (volatile uint8_t *)kmap(notify_base, 0x4000);
    g_devcfg = (volatile uint8_t *)kmap(dev_base, 0x4000);
    if (!g_common || !g_notify || !g_devcfg) return -1;
    g_common += ci.common_off;
    g_notify += ci.notify_off;
    g_devcfg += ci.dev_off;
    g_notify_mult = ci.notify_mult ? ci.notify_mult : 1;

    if (ci.isr_bar >= 0) {
        uint32_t isr_base = vg_bar_addr(d, ci.isr_bar);
        if (isr_base) {
            uint8_t *m = (uint8_t*)kmap(isr_base, 0x4000);
            if (m) g_isr = (volatile uint8_t*)(m + ci.isr_off);
        }
    }

    uint32_t scanouts = *(volatile uint32_t *)(g_devcfg + VIO_GPU_SCANOUTS);
    kprintf("[VGPU] modern num_scanouts=%u\n", scanouts);
    if (!scanouts) return -1;

    g_common[VCM_DEV_STATUS] = 0;
    vg_delay();
    g_common[VCM_DEV_STATUS] = VIRTIO_STATUS_ACK;
    g_common[VCM_DEV_STATUS] = VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER;

    *(volatile uint32_t *)(g_common + VCM_DEV_FEATURE_SEL) = 0;
    uint32_t feat_lo = *(volatile uint32_t *)(g_common + VCM_DEV_FEATURE);
    *(volatile uint32_t *)(g_common + VCM_DEV_FEATURE_SEL) = 1;
    uint32_t feat_hi = *(volatile uint32_t *)(g_common + VCM_DEV_FEATURE);
    if (!(feat_hi & 1u)) {
        kprintf("[VGPU] VIRTIO_F_VERSION_1 missing (lo=%x hi=%x)\n",
                feat_lo, feat_hi);
        return -1;
    }
    (void)feat_lo;

    *(volatile uint32_t *)(g_common + VCM_DRV_FEATURE_SEL) = 0;
    *(volatile uint32_t *)(g_common + VCM_DRV_FEATURE) = 0;
    *(volatile uint32_t *)(g_common + VCM_DRV_FEATURE_SEL) = 1;
    *(volatile uint32_t *)(g_common + VCM_DRV_FEATURE) = 1u;

    g_common[VCM_DEV_STATUS] = VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER |
                               VIRTIO_STATUS_FEATURES_OK;
    if (!(g_common[VCM_DEV_STATUS] & VIRTIO_STATUS_FEATURES_OK)) {
        kprintf("[VGPU] FEATURES_OK rejected\n");
        return -1;
    }

    if (vg_modern_queue() < 0) {
        kprintf("[VGPU] modern queue failed\n");
        return -1;
    }

    g_common[VCM_DEV_STATUS] = VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER |
                               VIRTIO_STATUS_FEATURES_OK |
                               VIRTIO_STATUS_DRIVER_OK;
    g_modern = 1;
    g_active = 1;
    return 0;
}

static int vg_legacy_init(const struct pci_device *d) {
    g_io = (uint16_t)PCI_BAR_IO_ADDR(d->bar[0]);

    uint32_t cmd = pci_read_config(d->bus, d->slot, d->func, PCI_COMMAND);
    pci_write_config(d->bus, d->slot, d->func, PCI_COMMAND,
                     (cmd & 0xFFFF0000u) | 0x7u);

    outb(g_io + VIO_STATUS, 0);
    vg_delay();
    outb(g_io + VIO_STATUS, VIRTIO_STATUS_ACK);
    outb(g_io + VIO_STATUS, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER);

    (void)inl(g_io + VIO_HOST_FEATURES);
    outl(g_io + VIO_GUEST_FEATURES, 0);
    outb(g_io + VIO_STATUS, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER |
                            VIRTIO_STATUS_FEATURES_OK);

    uint32_t scanouts = inl(g_io + VIO_DEVICE_CONFIG + VIO_GPU_SCANOUTS);
    kprintf("[VGPU] legacy num_scanouts=%u\n", scanouts);
    if (!scanouts) return -1;

    if (vg_legacy_queue(g_io) < 0) return -1;

    outb(g_io + VIO_STATUS, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER |
                            VIRTIO_STATUS_FEATURES_OK |
                            VIRTIO_STATUS_DRIVER_OK);
    g_modern = 0;
    g_active = 1;
    return 0;
}

static const struct pci_device *vg_find_device(void) {
    const struct pci_device *d;
    d = pci_find(VIRTIO_VENDOR, VIRTIO_DEV_VGA);
    if (d) return d;
    d = pci_find(VIRTIO_VENDOR, VIRTIO_DEV_GPU);
    if (d) return d;
    d = pci_find(VIRTIO_VENDOR, VIRTIO_DEV_GPU_MOD);
    if (d) return d;

    for (int i = 0; i < pci_device_count(); i++) {
        d = pci_device_at(i);
        if (d && d->vendor_id == VIRTIO_VENDOR) return d;
    }
    return NULL;
}

static int vg_finish_init(void) {
    g_cmd_phys = pmm_alloc_page();
    g_resp_phys = pmm_alloc_page();
    if (!g_cmd_phys || !g_resp_phys) return -1;
    g_cmd = kmap(g_cmd_phys, 0x1000);
    g_resp = kmap(g_resp_phys, 0x1000);
    if (!g_cmd || !g_resp) return -1;
    memset(g_cmd, 0, 0x1000);
    memset(g_resp, 0, 0x1000);

    g_fb_phys = pmm_alloc_pages(VGPU_BYTES / 0x1000);
    if (!g_fb_phys) return -1;
    g_fb_virt = (uint32_t *)kmap(g_fb_phys, VGPU_BYTES);
    if (!g_fb_virt) return -1;
    memset(g_fb_virt, 0, VGPU_BYTES);

    if (vg_create_resource() < 0) return -1;

    struct fb_info *fb = fb_get();
    uint32_t back_phys = pmm_alloc_pages(VGPU_BYTES / 0x1000);
    uint32_t screen_phys = pmm_alloc_pages(VGPU_BYTES / 0x1000);
    if (!back_phys || !screen_phys) return -1;
    fb->width = VGPU_W;
    fb->height = VGPU_H;
    fb->pitch = VGPU_PITCH;
    fb->bpp = 32;
    fb->flags |= FB_INFO_DIRECT;
    fb->phys = g_fb_phys;
    fb->virt = g_fb_virt;
    fb->back = (uint32_t *)kmap(back_phys, VGPU_BYTES);
    fb->screen = (uint32_t *)kmap(screen_phys, VGPU_BYTES);
    if (!fb->back || !fb->screen) return -1;
    memset(fb->back, 0, VGPU_BYTES);
    memset(fb->screen, 0, VGPU_BYTES);
    fb->valid = 1;

    virtio_gpu_flush_rect(0, 0, VGPU_W, VGPU_H);
    kprintf("[VGPU] active (%s): %ux%u resource=%u\n",
            g_modern ? "modern" : "legacy", VGPU_W, VGPU_H,
            VGPU_RESOURCE_ID);
    return 0;
}

int virtio_gpu_init(void) {
    const struct pci_device *dev = vg_find_device();
    if (!dev) {
        kprintf("[VGPU] no virtio display device\n");
        return -1;
    }
    kprintf("[VGPU] found %04x:%04x bar0=0x%x\n",
            dev->vendor_id, dev->device_id, dev->bar[0]);

    uint32_t pcmd = pci_read_config(dev->bus, dev->slot, dev->func,
                                    PCI_COMMAND);
    pci_write_config(dev->bus, dev->slot, dev->func, PCI_COMMAND,
                     (pcmd & 0xFFFF0000u) | 0x7u);

    int ok;
    if (PCI_BAR_IS_IO(dev->bar[0]))
        ok = vg_legacy_init(dev);
    else
        ok = vg_modern_init(dev);
    if (ok < 0) {
        kprintf("[VGPU] init failed, fallback to VBE framebuffer\n");
        return -1;
    }
    if (vg_finish_init() < 0) {
        kprintf("[VGPU] framebuffer setup failed\n");
        g_active = 0;
        return -1;
    }
    if (dev->interrupt_line < IRQ_MAX) {
        if (irq_register(dev->interrupt_line, virtio_gpu_irq, "virtio-gpu") == OK)
            kprintf("[VGPU] IRQ %d enabled\n", dev->interrupt_line);
        else
            kprintf("[VGPU] IRQ %d register failed\n", dev->interrupt_line);
    }
    return 0;
}

int virtio_gpu_active(void) {
    return g_active;
}

static void vg_transfer_rect(int x0, int y0, int x1, int y1) {
    struct vg_transfer t;
    vg_cmd_hdr(&t.hdr, VGPU_CMD_TRANSFER_TO_HOST_2D);
    t.rect.x = (uint32_t)x0;
    t.rect.y = (uint32_t)y0;
    t.rect.w = (uint32_t)(x1 - x0);
    t.rect.h = (uint32_t)(y1 - y0);
    t.offset = (uint64_t)y0 * VGPU_PITCH + (uint64_t)x0 * 4;
    t.resource_id = VGPU_RESOURCE_ID;
    vg_submit(&t, sizeof(t));
}

static void vg_present_rect(int x0, int y0, int x1, int y1) {
    struct vg_flush f;
    vg_cmd_hdr(&f.hdr, VGPU_CMD_RESOURCE_FLUSH);
    f.rect.x = (uint32_t)x0;
    f.rect.y = (uint32_t)y0;
    f.rect.w = (uint32_t)(x1 - x0);
    f.rect.h = (uint32_t)(y1 - y0);
    f.resource_id = VGPU_RESOURCE_ID;
    vg_submit(&f, sizeof(f));
}

static int vg_clip_rect(int *x0, int *y0, int *x1, int *y1) {
    if (*x0 < 0) *x0 = 0;
    if (*y0 < 0) *y0 = 0;
    if (*x1 > VGPU_W) *x1 = VGPU_W;
    if (*y1 > VGPU_H) *y1 = VGPU_H;
    return *x1 > *x0 && *y1 > *y0;
}

void virtio_gpu_flush_rect(int x0, int y0, int x1, int y1) {
    if (!g_active) return;
    if (!vg_clip_rect(&x0, &y0, &x1, &y1)) return;

    vg_transfer_rect(x0, y0, x1, y1);
    vg_present_rect(x0, y0, x1, y1);
}

void virtio_gpu_flush_rects(const int *rects, int n) {
    if (!g_active || !rects || n <= 0) return;

    int ux0 = VGPU_W, uy0 = VGPU_H, ux1 = 0, uy1 = 0;
    for (int i = 0; i < n; i++) {
        int x0 = rects[i * 4 + 0];
        int y0 = rects[i * 4 + 1];
        int x1 = rects[i * 4 + 2];
        int y1 = rects[i * 4 + 3];
        if (!vg_clip_rect(&x0, &y0, &x1, &y1)) continue;

        vg_transfer_rect(x0, y0, x1, y1);
        if (x0 < ux0) ux0 = x0;
        if (y0 < uy0) uy0 = y0;
        if (x1 > ux1) ux1 = x1;
        if (y1 > uy1) uy1 = y1;
    }
    if (ux1 > ux0 && uy1 > uy0)
        vg_present_rect(ux0, uy0, ux1, uy1);
}
