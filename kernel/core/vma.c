#include <vma.h>
#include <memory_layout.h>
#include <shm.h>
#include <file_map.h>
#include <task.h>
#include <vmm.h>
#include <heap.h>
#include <errno.h>
#include <printf.h>
#include <stddef.h>

static uint32_t page_align_down(uint32_t addr) { return addr & ~0xFFFu; }
static uint32_t page_align_up(uint32_t addr)   { return (addr + 0xFFF) & ~0xFFFu; }

/* 防止已损坏的 vma_list 指针被解引用导致内核 panic。 */
static int vma_node_bad(const struct vma *v) {
    uint32_t p = (uint32_t)v;
    if (p < KERNEL_VIRT_BASE + 0x00100000u ||
        p >= KERNEL_VIRT_BASE + 0x40000000u || (p & 3u)) return 1;
    if (v->start >= v->end || v->end > USER_SPACE_END + 1u) return 1;
    return 0;
}

void vma_init(void) {}

struct vma *vma_find(struct task *t, uint32_t addr) {
    if (!t) return NULL;
    struct vma *prev = NULL;
    for (struct vma *v = t->vma_list; v; prev = v, v = v->next) {
        if (vma_node_bad(v)) {
            /* 只切断损坏节点，保留前面仍然有效的映射。 */
            if (prev) prev->next = NULL;
            else t->vma_list = NULL;
            return NULL;
        }
        if (addr >= v->start && addr < v->end) return v;
        if (addr < v->start) break;
    }
    return NULL;
}

int vma_insert(struct task *t, uint32_t start, uint32_t end,
               uint32_t flags, uint8_t type,
               struct shm *shm, uint32_t shm_offset) {
    if (!t) return EINVAL;

    start = page_align_down(start);
    end   = page_align_up(end);
    if (start >= end) return EINVAL;
    if (start < USER_SPACE_START || end > USER_SPACE_END + 1u)
        return EINVAL;

    for (struct vma *v = t->vma_list; v; v = v->next) {
        if (vma_node_bad(v)) { t->vma_list = NULL; break; }
        if (v->start >= end) break;
        if (start < v->end && end > v->start) return EEXIST;
    }

    struct vma *node = (struct vma*)kmalloc(sizeof(struct vma));
    if (!node) return ENOMEM;

    node->start      = start;
    node->end        = end;
    node->flags      = flags;
    node->type       = type;
    node->shm        = shm;
    node->shm_offset = shm_offset;
    
    /* filemap 由外部（如 sys_mmap）在插入后赋值，初始为 NULL */
    node->filemap        = NULL;
    node->filemap_offset = 0;

    node->reserved[0] = node->reserved[1] = node->reserved[2] = 0;
    node->next       = NULL;

    if (shm) shm_ref(shm);

    if (!t->vma_list || start < t->vma_list->start) {
        node->next = t->vma_list;
        t->vma_list = node;
        vmm_as_update(t->pgd, t->vma_list);
        return OK;
    }
    struct vma *prev = t->vma_list;
    while (prev->next && prev->next->start < start) {
        prev = prev->next;
    }
    node->next = prev->next;
    prev->next = node;
    vmm_as_update(t->pgd, t->vma_list);
    return OK;
}

void vma_remove_range(struct task *t, uint32_t start, uint32_t end) {
    if (!t || start >= end) return;

    struct vma **pp = &t->vma_list;
    while (*pp) {
        struct vma *v = *pp;
        if (vma_node_bad(v)) { *pp = NULL; return; }
        if (v->end <= start || v->start >= end) {
            pp = &v->next;
            continue;
        }

        if (v->start < start && v->end > end) {
            /* 拆成左右两段。两者都引用同一个对象（如果有）。 */
            struct vma *right = (struct vma*)kmalloc(sizeof(struct vma));
            if (!right) {
                KLOG_WARN("VMA: kmalloc failed, skipping split\n");
                pp = &v->next;
                continue;
            }
            right->start      = end;
            right->end        = v->end;
            right->flags      = v->flags;
            right->type       = v->type;
            right->shm        = v->shm;
            right->shm_offset = v->shm_offset + (end - v->start) / 0x1000;
            
            right->filemap        = v->filemap;
            right->filemap_offset = v->filemap_offset + (end - v->start) / 0x1000;
            
            right->reserved[0] = right->reserved[1] = right->reserved[2] = 0;
            right->next       = v->next;

            v->end = start;

            if (v->shm) shm_ref(v->shm);
            if (v->filemap) file_map_ref(v->filemap);

            v->next = right;
            pp = &right->next;
        } else if (v->start < start) {
            /* 切掉右半部分 */
            v->end = start;
            pp = &v->next;
        } else if (v->end > end) {
            /* 切掉左半部分。偏移量前进。 */
            uint32_t shift = (end - v->start) / 0x1000;
            v->start = end;
            
            if (v->shm) v->shm_offset += shift;
            if (v->filemap) v->filemap_offset += shift;
            
            pp = &v->next;
        } else {
            /* 完全包含：删除 */
            if (v->shm) shm_unref(v->shm);
            if (v->filemap) file_map_unref(v->filemap);
            
            *pp = v->next;
            kfree(v);
        }
    }
    vmm_as_update(t->pgd, t->vma_list);
}

void vma_free_all(struct task *t) {
    if (!t) return;
    struct vma *v = t->vma_list;
    while (v) {
        if (vma_node_bad(v)) { t->vma_list = NULL; return; }
        struct vma *next = v->next;
        if (v->shm) shm_unref(v->shm);
        if (v->filemap) file_map_unref(v->filemap);
        kfree(v);
        v = next;
    }
    t->vma_list = NULL;
}