#include <irq.h>
#include <errno.h>
#include <printf.h>
#include <string.h>
#include <stddef.h>
#include <idt.h>

struct irq_handler {
    irq_handler_fn fn;
    const char    *name;
    uint32_t       count;
};

struct irq_slot {
    uint32_t count;
    struct irq_handler handlers[IRQ_MAX_HANDLERS];
};

static struct irq_slot g_slots[IRQ_MAX];

void irq_init(void) {
    memset(g_slots, 0, sizeof(g_slots));
}

int irq_register(uint8_t irq, irq_handler_fn fn, const char *name) {
    if (irq >= IRQ_MAX || !fn) return EINVAL;

    struct irq_slot *s = &g_slots[irq];
    for (int i = 0; i < IRQ_MAX_HANDLERS; i++) {
        if (s->handlers[i].fn == fn) return EBUSY;   /* 重复注册 */
        if (!s->handlers[i].fn) {
            s->handlers[i].fn    = fn;
            s->handlers[i].name  = name;
            s->handlers[i].count = 0;

            /* 取消 PIC 屏蔽，否则驱动收不到中断。共享 IRQ 只解屏蔽一次。 */
            pic_unmask_irq(irq);

            kprintf("[IRQ] Registered IRQ %d: %s\n",
                    irq, name ? name : "(unnamed)");
            return OK;
        }
    }
    return EBUSY;
}

int irq_unregister(uint8_t irq) {
    if (irq >= IRQ_MAX) return EINVAL;
    struct irq_slot *s = &g_slots[irq];
    int any = 0;
    for (int i = 0; i < IRQ_MAX_HANDLERS; i++) {
        if (s->handlers[i].fn) any = 1;
        s->handlers[i].fn = NULL;
        s->handlers[i].name = NULL;
    }
    if (!any) return EINVAL;
    return OK;
}

void irq_dispatch(uint8_t irq) {
    if (irq >= IRQ_MAX) return;
    struct irq_slot *s = &g_slots[irq];
    s->count++;
    /* 共享 IRQ：每个 handler 自行检查设备状态并返回；未触发的设备
     * handler 应快速返回。 */
    for (int i = 0; i < IRQ_MAX_HANDLERS; i++) {
        if (!s->handlers[i].fn) continue;
        s->handlers[i].count++;
        s->handlers[i].fn();
    }
}

void irq_stats(void) {
    kprintf("[IRQ] Stats:\n");
    for (int i = 0; i < IRQ_MAX; i++) {
        struct irq_slot *s = &g_slots[i];
        int any = 0;
        for (int h = 0; h < IRQ_MAX_HANDLERS; h++)
            if (s->handlers[h].fn) any = 1;
        if (!s->count && !any) continue;
        kprintf("  IRQ %2d total=%u\n", i, s->count);
        for (int h = 0; h < IRQ_MAX_HANDLERS; h++) {
            if (!s->handlers[h].fn) continue;
            kprintf("    %-16s count=%u\n",
                    s->handlers[h].name ? s->handlers[h].name : "(unnamed)",
                    s->handlers[h].count);
        }
    }
}