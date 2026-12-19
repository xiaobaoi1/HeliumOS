#include <audio.h>
#include <pci.h>
#include <io.h>
#include <printf.h>
#include <stdint.h>
#include <errno.h>
#include <pmm.h>
#include <kmap.h>
#include <memory_layout.h>
#include <scheduler.h>
#include <uaccess.h>
#include <string.h>

#define AC97_VENDOR          0x8086
#define AC97_DEVICE          0x2415
#define AC97_REG_RESET       0x00
#define AC97_REG_MASTER_VOL  0x02
#define AC97_REG_PCM_VOL     0x18

#define AC97_PO_BDBAR        0x10
#define AC97_PO_LVI          0x15
#define AC97_PO_STATUS       0x16
#define AC97_PO_CONTROL      0x1B
#define AC97_PO_SR_DCH       0x0001
#define AC97_PO_SR_LVBCI     0x0004
#define AC97_PO_SR_FIFOE     0x0010
#define AC97_PO_SR_CLEAR     0x001C
#define AC97_DMA_LIMIT       0x08000000u
#define AUDIO_MAX_WAV_BYTES  (4u * 1024u * 1024u)
#define AUDIO_MAX_PCM_BYTES  (1u * 1024u * 1024u)
#define AUDIO_DMA_CHUNK      65532u
#define AUDIO_SAMPLE_RATE    48000u

struct ac97_bdl_entry {
    uint32_t address;
    uint16_t samples;
    uint16_t flags;
} __attribute__((packed));

static uint16_t g_ac97_nam;
static uint16_t g_ac97_nabm;
static int g_volume = 80;
static int g_audio_playing;

static uint16_t ac97_read(uint16_t base, uint8_t reg) {
    return inw((uint16_t)(base + reg));
}

static void ac97_write(uint16_t base, uint8_t reg, uint16_t val) {
    outw((uint16_t)(base + reg), val);
    (void)inb(0x80);
}

static uint16_t volume_reg(int percent) {
    if (percent <= 0) return 0x8000;
    if (percent > 100) percent = 100;

    uint32_t attenuation = (uint32_t)(100 - percent) * 31u / 100u;
    return (uint16_t)((attenuation << 8) | attenuation);
}

void audio_set_volume(int percent) {
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    g_volume = percent;
    if (g_ac97_nam)
        ac97_write(g_ac97_nam, AC97_REG_MASTER_VOL, volume_reg(percent));
}

int audio_get_volume(void) {
    return g_volume;
}

static uint16_t wav_u16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t wav_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t ac97_dma_read_status(void) {
    return inw((uint16_t)(g_ac97_nabm + AC97_PO_STATUS));
}

static int ac97_dma_low_memory(uint32_t phys, uint32_t bytes) {
    uint64_t end = (uint64_t)phys + bytes;
    return phys != 0 && end <= AC97_DMA_LIMIT;
}

int audio_play_wav(uint32_t user_buffer, uint32_t length) {
    uint8_t head[16];
    uint8_t chunk_header[8];
    uint8_t input[1024];
    uint32_t riff_end;
    uint32_t offset;
    uint32_t fmt_offset = 0;
    uint32_t data_offset = 0;
    uint32_t data_size = 0;
    uint16_t channels = 0;
    uint16_t bits = 0;
    uint16_t block_align = 0;
    uint32_t sample_rate = 0;
    uint32_t byte_rate = 0;
    int have_fmt = 0;
    int have_data = 0;
    int dma_safe_to_free = 1;
    int dma_controller_stuck = 0;
    int result = EINVAL;
    uint32_t dma_phys = 0;
    uint32_t dma_pages = 0;
    uint32_t bdl_phys = 0;
    uint32_t frames;
    uint32_t pcm_bytes;
    uint32_t input_offset;
    uint32_t output_offset;

    if (!g_ac97_nabm) return ENODEV;
    if (g_audio_playing) return EBUSY;
    if (!user_buffer) return EFAULT;
    if (length < 12) return EINVAL;
    if (length > AUDIO_MAX_WAV_BYTES) return ERANGE;
    if (check_user_range(user_buffer, length) < 0) return EFAULT;
    g_audio_playing = 1;

    if (copy_from_user(head, user_buffer, 12) < 0) {
        result = EFAULT;
        goto done;
    }
    if (memcmp(head, "RIFF", 4) != 0 ||
        memcmp(head + 8, "WAVE", 4) != 0) {
        result = EINVAL;
        goto done;
    }
    {
        uint64_t end = (uint64_t)wav_u32(head + 4) + 8u;
        if (end < 12 || end > length) {
            result = EINVAL;
            goto done;
        }
        riff_end = (uint32_t)end;
    }

    offset = 12;
    while (offset < riff_end) {
        uint32_t chunk_size;
        uint64_t chunk_end;
        uint64_t next;

        if ((uint64_t)offset + sizeof(chunk_header) > riff_end ||
            copy_from_user(chunk_header, user_buffer + offset,
                           sizeof(chunk_header)) < 0) {
            result = EFAULT;
            goto done;
        }
        chunk_size = wav_u32(chunk_header + 4);
        chunk_end = (uint64_t)offset + sizeof(chunk_header) + chunk_size;
        next = chunk_end + (chunk_size & 1u);
        if (chunk_end > riff_end || next > riff_end) {
            result = EINVAL;
            goto done;
        }

        if (memcmp(chunk_header, "fmt ", 4) == 0) {
            if (have_fmt || chunk_size < 16) {
                result = EINVAL;
                goto done;
            }
            fmt_offset = offset + sizeof(chunk_header);
            if (copy_from_user(head, user_buffer + fmt_offset, 16) < 0) {
                result = EFAULT;
                goto done;
            }
            if (wav_u16(head) != 1) {
                result = EINVAL;
                goto done;
            }
            channels = wav_u16(head + 2);
            sample_rate = wav_u32(head + 4);
            byte_rate = wav_u32(head + 8);
            block_align = wav_u16(head + 12);
            bits = wav_u16(head + 14);
            have_fmt = 1;
        } else if (memcmp(chunk_header, "data", 4) == 0) {
            if (have_data) {
                result = EINVAL;
                goto done;
            }
            data_offset = offset + sizeof(chunk_header);
            data_size = chunk_size;
            have_data = 1;
        }
        offset = (uint32_t)next;
    }

    if (!have_fmt || !have_data || data_size == 0 ||
        (channels != 1 && channels != 2) ||
        (bits != 8 && bits != 16) ||
        sample_rate != AUDIO_SAMPLE_RATE ||
        block_align != channels * (bits / 8u) ||
        byte_rate != sample_rate * (uint32_t)block_align ||
        data_size % block_align != 0) {
        result = EINVAL;
        goto done;
    }

    frames = data_size / block_align;
    {
        uint64_t expanded = (uint64_t)frames * 4u;
        if (expanded == 0 || expanded > AUDIO_MAX_PCM_BYTES) {
            result = ERANGE;
            goto done;
        }
        pcm_bytes = (uint32_t)expanded;
    }

    dma_pages = (pcm_bytes + PAGE_SIZE - 1u) / PAGE_SIZE;
    dma_phys = pmm_alloc_pages(dma_pages);
    if (!dma_phys) {
        result = ENOMEM;
        goto done;
    }
    if (!ac97_dma_low_memory(dma_phys, dma_pages * PAGE_SIZE)) {
        pmm_free_pages(dma_phys, dma_pages);
        dma_phys = 0;
        result = ENOMEM;
        goto done;
    }

    bdl_phys = pmm_alloc_page();
    if (!bdl_phys) {
        result = ENOMEM;
        goto cleanup;
    }
    if (!ac97_dma_low_memory(bdl_phys, PAGE_SIZE)) {
        pmm_free_page(bdl_phys);
        bdl_phys = 0;
        result = ENOMEM;
        goto cleanup;
    }

    input_offset = 0;
    output_offset = 0;
    while (input_offset < data_size) {
        uint32_t batch = data_size - input_offset;
        uint32_t in_pos;
        uint32_t out_pos;
        uint32_t batch_frames;

        if (batch > sizeof(input)) batch = sizeof(input);
        batch -= batch % block_align;
        if (batch == 0 ||
            copy_from_user(input, user_buffer + data_offset + input_offset,
                           batch) < 0) {
            result = EFAULT;
            goto cleanup;
        }

        batch_frames = batch / block_align;
        in_pos = 0;
        out_pos = output_offset;
        for (uint32_t frame = 0; frame < batch_frames; frame++) {
            uint16_t left;
            uint16_t right;
            if (bits == 8) {
                left = (uint16_t)(((int)input[in_pos] - 128) << 8);
                right = channels == 1
                    ? left
                    : (uint16_t)(((int)input[in_pos + 1] - 128) << 8);
            } else {
                left = wav_u16(input + in_pos);
                right = channels == 1 ? left : wav_u16(input + in_pos + 2);
            }
            ((uint8_t*)PHYS_TO_VIRT(dma_phys))[out_pos++] = (uint8_t)left;
            ((uint8_t*)PHYS_TO_VIRT(dma_phys))[out_pos++] = (uint8_t)(left >> 8);
            ((uint8_t*)PHYS_TO_VIRT(dma_phys))[out_pos++] = (uint8_t)right;
            ((uint8_t*)PHYS_TO_VIRT(dma_phys))[out_pos++] = (uint8_t)(right >> 8);
            in_pos += block_align;
        }
        input_offset += batch;
        output_offset = out_pos;
    }

    {
        struct ac97_bdl_entry *bdl =
            (struct ac97_bdl_entry*)PHYS_TO_VIRT(bdl_phys);
        uint32_t remaining = pcm_bytes;
        uint32_t address = dma_phys;
        uint32_t entries = 0;

        while (remaining) {
            uint32_t count = remaining > AUDIO_DMA_CHUNK
                ? AUDIO_DMA_CHUNK : remaining;
            if (entries >= PAGE_SIZE / sizeof(*bdl)) {
                result = ERANGE;
                goto cleanup;
            }
            bdl[entries].address = address;
            bdl[entries].samples = (uint16_t)(count / 2u);
            bdl[entries].flags = 0;
            address += count;
            remaining -= count;
            entries++;
        }

        outb((uint16_t)(g_ac97_nabm + AC97_PO_CONTROL), 0);
        outb((uint16_t)(g_ac97_nabm + AC97_PO_CONTROL), 0x02);
        {
            uint32_t spins;
            for (spins = 0; spins < 100000u; spins++) {
                if (!(inb((uint16_t)(g_ac97_nabm + AC97_PO_CONTROL)) & 0x02))
                    break;
            }
            if (spins == 100000u) {
                result = EIO;
                goto cleanup;
            }
        }
        outw((uint16_t)(g_ac97_nabm + AC97_PO_STATUS), AC97_PO_SR_CLEAR);
        __asm__ volatile("" ::: "memory");
        outl((uint16_t)(g_ac97_nabm + AC97_PO_BDBAR), bdl_phys);
        outb((uint16_t)(g_ac97_nabm + AC97_PO_LVI), (uint8_t)(entries - 1u));
        __asm__ volatile("" ::: "memory");
        outb((uint16_t)(g_ac97_nabm + AC97_PO_CONTROL), 0x01);
    }

    {
        uint64_t start_ticks = get_ticks();
        uint64_t duration_ticks =
            ((frames * 1000u + AUDIO_SAMPLE_RATE - 1u) /
             AUDIO_SAMPLE_RATE) + 2000u;
        result = 0;
        __asm__ volatile("sti" ::: "memory");
        for (;;) {
            uint16_t status = ac97_dma_read_status();
            if (status & AC97_PO_SR_FIFOE) {
                result = EIO;
                break;
            }
            if ((status & (AC97_PO_SR_DCH | AC97_PO_SR_LVBCI)) ==
                (AC97_PO_SR_DCH | AC97_PO_SR_LVBCI))
                break;
            if (get_ticks() - start_ticks > duration_ticks) {
                result = ETIMEDOUT;
                break;
            }
            __asm__ volatile("hlt");
        }
        __asm__ volatile("cli" ::: "memory");
        outb((uint16_t)(g_ac97_nabm + AC97_PO_CONTROL), 0);
        {
            uint32_t spins;
            for (spins = 0; spins < 100000u; spins++) {
                if (ac97_dma_read_status() & AC97_PO_SR_DCH) break;
            }
            if (spins == 100000u) {
                result = EIO;
                dma_safe_to_free = 0;
                dma_controller_stuck = 1;
                kprintf("[AUDIO] AC97 DMA did not halt; keeping buffers reserved\n");
            }
        }
        outw((uint16_t)(g_ac97_nabm + AC97_PO_STATUS), AC97_PO_SR_CLEAR);
        if (dma_controller_stuck) g_ac97_nabm = 0;
    }

cleanup:
    if (dma_safe_to_free) {
        if (bdl_phys) pmm_free_page(bdl_phys);
        if (dma_phys) pmm_free_pages(dma_phys, dma_pages);
    }
done:
    g_audio_playing = 0;
    return result;
}

int audio_init(void) {
    g_ac97_nam = 0;
    g_ac97_nabm = 0;
    const struct pci_device *dev = pci_find(AC97_VENDOR, AC97_DEVICE);
    if (!dev) {
        const struct pci_device *hda = pci_find_class(0x04, 0x03);
        if (hda) {
            uint32_t bar = hda->bar[0];
            uint32_t phys = PCI_BAR_MEM_ADDR(bar);
            if (!(bar & 1) && phys != 0) {
                volatile uint32_t *mmio =
                    (volatile uint32_t*)kmap(phys, 0x1000);
                if (mmio) {
                    uint16_t gcap = (uint16_t)(mmio[0] & 0xFFFF);
                    uint16_t states = (uint16_t)(mmio[2] & 0xFFFF);
                    kmap_free((void*)mmio, 0x1000);
                    kprintf("[AUDIO] HDA loaded: vendor=%04x device=%04x "
                            "gcap=%04x codecs=%04x\n",
                            hda->vendor_id, hda->device_id, gcap, states);
                    return 0;
                }
            }
            kprintf("[AUDIO] HDA found but MMIO unavailable\n");
            return -1;
        }
        kprintf("[AUDIO] no supported sound card found\n");
        return -1;
    }

    uint32_t bar0 = dev->bar[0];
    uint32_t bar1 = dev->bar[1];
    if (!(bar0 & 1) || !(bar1 & 1)) {
        kprintf("[AUDIO] AC97 NAM/NABM BAR is not I/O space\n");
        return -1;
    }
    uint16_t io = (uint16_t)PCI_BAR_IO_ADDR(bar0);
    uint16_t bm = (uint16_t)PCI_BAR_IO_ADDR(bar1);
    if (!io || !bm || io > 0xFFD4u || bm > 0xFFE0u) {
        kprintf("[AUDIO] AC97 I/O BAR address is invalid\n");
        return -1;
    }
    g_ac97_nam = io;
    g_ac97_nabm = bm;

    uint32_t cmd = pci_read_config(dev->bus, dev->slot, dev->func,
                                   PCI_COMMAND);
    cmd |= 0x5;
    pci_write_config(dev->bus, dev->slot, dev->func, PCI_COMMAND, cmd);

    ac97_write(io, AC97_REG_RESET, 1);
    for (volatile int i = 0; i < 100000; i++) { }
    uint16_t id = ac97_read(io, 0x28);
    uint16_t vol = ac97_read(io, AC97_REG_MASTER_VOL);
    if (id == 0xFFFF && vol == 0xFFFF) {
        kprintf("[AUDIO] AC97 at I/O 0x%x probe failed\n", io);
        return -1;
    }

    audio_set_volume(g_volume);
    /* Keep PCM at unity gain; master volume is the single attenuation stage. */
    ac97_write(io, AC97_REG_PCM_VOL, 0x0000);
    kprintf("[AUDIO] AC97 loaded successfully: vendor=%04x device=%04x "
            "io=0x%x ext_id=%04x\n",
            dev->vendor_id, dev->device_id, io, id);
    return 0;
}
