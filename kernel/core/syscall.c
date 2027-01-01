#include <syscall.h>
#include <memory_layout.h>
#include <printf.h>
#include <serial.h>
#include <task.h>
#include <stdint.h>
#include <vmm.h>
#include <pmm.h>
#include <keyboard.h>
#include <screen.h>
#include <stddef.h>
#include <errno.h>
#include <fs.h>
#include <device.h>
#include <path.h>
#include <proc.h>
#include <signal.h>
#include <ipc.h>
#include <uaccess.h>
#include <rtc.h>
#include <acpi.h>
#include <shm.h>
#include <vma.h>
#include <net_sock.h>
#include <fb.h>
#include <display.h>
#include <input.h>
#include <pty.h>
#include <net_proto.h>
#include <string.h>
#include <elf.h>
#include <heap.h>
#include <scheduler.h>
#include <devtree.h>
#include <blockdev.h>
#include <file_map.h>
#include <audio.h>
#include <random.h>
#include <vfs.h>
#include <virtio_gpu.h>

#define PROT_READ   0x01
#define PROT_WRITE  0x02
#define PROT_EXEC   0x04

#define MAP_PRIVATE    0x01
#define MAP_SHARED     0x02
#define MAP_ANONYMOUS  0x04
#define MAP_FILE       0x08
#define MAP_FIXED      0x10

#define MMAP_BASE  0x60000000u
#define MMAP_END   0x70000000u

#define PROC_LIST_MAX 64
#define SPAWN_INHERIT_MAX 4

/* 用户态结构体镜像。字段顺序和 user/libc/include/syscall.h 保持一致。
 * size 用于版本兼容：内核只读 min(size, 本结构体大小) 字节。 */
struct spawn_params {
    uint32_t size;
    int32_t  in_fd;
    int32_t  out_fd;
    int32_t  err_fd;
    int32_t  in_pipe;
    int32_t  out_pipe;
    int32_t  err_pipe;
    int32_t  in_pty;
    int32_t  out_pty;
    int32_t  err_pty;
    uint32_t flags;
    uint32_t envp;
    uint32_t out_pid;
    uint32_t child_class;
    uint32_t child_caps;
    /* 凭证覆盖：0xFFFFFFFF = 继承父进程；仅 euid==0 的父进程可指定 */
    uint32_t child_uid;
    uint32_t child_gid;
    uint32_t child_groups;      /* u16 数组用户指针 */
    uint32_t child_ngroups;     /* 最多 TASK_GROUPS_MAX */
    /* 精确句柄继承：把父进程的 inherit_from[i] 句柄复制到子进程的
     * 固定槽位 inherit_to[i]。用于把认证服务通道交给 TERM/LOGON。 */
    uint32_t inherit_count;
    int32_t  inherit_from[SPAWN_INHERIT_MAX];
    int32_t  inherit_to[SPAWN_INHERIT_MAX];
    /* 登录会话：0 = 继承父进程；仅 root 可指定其他会话 */
    uint32_t child_session;
    /* 令牌选择：<0 不继承；0 继承父进程 slot 0；>0 指定父进程槽位 */
    int32_t  spawn_token;
};

#define SPAWN_CRED_INHERIT 0xFFFFFFFFu

/* 写标准流。stream = 1 (stdout) / 2 (stderr)。
 *
 * 命名空间说明：
 *   stream         标准流编号（0=stdin, 1=stdout, 2=stderr）——非负小整数
 *   fs fd          文件句柄（fs_handles 索引）
 *   ipc/pty handle 管道/伪终端句柄
 *   dev handle     设备句柄
 *   proc handle    进程句柄
 *   sock handle    套接字句柄
 * 都是 int，但分属独立编号空间——不要混用。 */
static int sys_write(int stream, const char *buf, uint32_t count) {
    if (stream != STREAM_STDOUT && stream != STREAM_STDERR) return EINVAL;
    if (!buf || count == 0) return EINVAL;
    if (check_user_range((uint32_t)buf, count) < 0) return EFAULT;

    struct task *cur = get_current_task();
    if (!cur) return EINVAL;

    struct io_slot *slot = (stream == STREAM_STDOUT)
                           ? &cur->stdout_slot : &cur->stderr_slot;

    /* stderr 镜像到串口便于调试；管道 stderr 可能是二进制协议帧
     * （例如登录成功信号），不能当作文本输出。 */
    if (stream == STREAM_STDERR && slot->type != IO_SLOT_PIPE_WRITE) {
        serial_write_nstring(buf, count);
    }

    switch (slot->type) {
        case IO_SLOT_DEFAULT:
            return EINVAL;
        case IO_SLOT_FILE: {
            int h = slot->fd;
            if (h < 0 || h >= FS_MAX_HANDLES) return EINVAL;
            if (!cur->fs_handles[h].used) return EINVAL;
            return fs_write(h, buf, count);
        }
        case IO_SLOT_PIPE_WRITE: {
            int h = slot->fd;
            if (h < 0 || h >= IPC_MAX_HANDLES) return EINVAL;
            if (!cur->ipc_handles[h].used) return EINVAL;
            return pipe_write(cur->ipc_handles[h].pipe,
                              (const uint8_t*)buf, count);
        }
        case IO_SLOT_PTY_MASTER: {
            int h = slot->fd;
            if (h < 0 || h >= PTY_MAX_HANDLES) return EINVAL;
            if (!cur->pty_handles[h].used) return EINVAL;
            return sys_pty_write(h, buf, count);
        }
        case IO_SLOT_PTY_SLAVE: {
            int h = slot->fd;
            if (h < 0 || h >= PTY_MAX_HANDLES) return EINVAL;
            if (!cur->pty_handles[h].used) return EINVAL;
            return sys_pty_write(h, buf, count);
        }
        case IO_SLOT_NULL:
            return (int)count;
        default:
            return ENOSYS;
    }
}

/* 读标准输入。stream = 0 (stdin)。 */
static int sys_read(int stream, char *buf, uint32_t count) {
    if (stream != STREAM_STDIN) return EINVAL;
    if (!buf || count == 0) return EINVAL;
    if (check_user_range((uint32_t)buf, count) < 0) return EFAULT;

    struct task *cur = get_current_task();
    if (!cur) return EINVAL;

    switch (cur->stdin_slot.type) {
        case IO_SLOT_DEFAULT:
            return EINVAL;
        case IO_SLOT_FILE: {
            int h = cur->stdin_slot.fd;
            if (h < 0 || h >= FS_MAX_HANDLES) return EINVAL;
            if (!cur->fs_handles[h].used) return EINVAL;
            return fs_read(h, buf, count);
        }
        case IO_SLOT_PIPE_READ: {
            int h = cur->stdin_slot.fd;
            if (h < 0 || h >= IPC_MAX_HANDLES) return EINVAL;
            if (!cur->ipc_handles[h].used) return EINVAL;
            return pipe_read(cur->ipc_handles[h].pipe,
                             (uint8_t*)buf, count);
        }
        case IO_SLOT_PTY_MASTER: {
            int h = cur->stdin_slot.fd;
            if (h < 0 || h >= PTY_MAX_HANDLES) return EINVAL;
            if (!cur->pty_handles[h].used) return EINVAL;
            return sys_pty_read(h, buf, count);
        }
        case IO_SLOT_PTY_SLAVE: {
            int h = cur->stdin_slot.fd;
            if (h < 0 || h >= PTY_MAX_HANDLES) return EINVAL;
            if (!cur->pty_handles[h].used) return EINVAL;
            return sys_pty_read(h, buf, count);
        }
        case IO_SLOT_NULL:
            return 0;
        default:
            return ENOSYS;
    }
}

/* 系统调用 exit */
static void sys_exit(int status) {
    KLOG_DBG("[SYSCALL] Process %d exiting with status %d\n", get_current_task()->pid, status);
    struct task *current = get_current_task();
    if (current) {
        task_exit(current, status);
    }
    while (1) __asm__("cli; hlt");
}

/* 通用等待逻辑。target == NULL 表示等任意子进程 */
static int wait_impl(struct task *cur, struct task *target,
                     int *status, uint32_t timeout_ms) {
    uint64_t deadline = 0;
    if (timeout_ms > 0) deadline = get_ticks() + timeout_ms;

    while (1) {
        /* 先清理 SIG_IGN 的 pending 信号——它们不该打断 wait */
        uint32_t pending = cur->pending_signals & ~cur->blocked_signals;
        for (int i = 1; i < 32; i++) {
            if ((pending & (1u << i)) &&
                cur->sig_actions[i].handler == SIG_IGN) {
                cur->pending_signals &= ~(1u << i);
                pending &= ~(1u << i);
            }
        }
        if (pending) return EINTR;
        /* 1. 目标已退出 */
        if (target) {
            if (target->zombie) {
                if (status) *status = target->exit_status;
                return OK;
            }
        } else {
            /* 等任意子进程：找第一个 zombie */
            for (int i = 0; i < PROC_MAX_HANDLES; i++) {
                if (!cur->proc_handles[i].used) continue;
                if (!(cur->proc_handles[i].access & PROC_WAIT)) continue;
                struct task *t = cur->proc_handles[i].task;
                if (t->zombie) {
                    if (status) *status = t->exit_status;
                    return OK;
                }
            }
            /* 检查是否还有活着的子进程 */
            int has_alive = 0;
            for (int i = 0; i < PROC_MAX_HANDLES; i++) {
                if (!cur->proc_handles[i].used) continue;
                if (!(cur->proc_handles[i].access & PROC_WAIT)) continue;
                if (!cur->proc_handles[i].task->zombie) {
                    has_alive = 1;
                    break;
                }
            }
            if (!has_alive) return ECHILD;
        }

        /* 2. 超时 */
        if (deadline > 0 && get_ticks() >= deadline) {
            return EAGAIN;
        }

        /* 3. 阻塞
         * schedule 会切走；被唤醒时从 switch_to 的 ret 返回，
         * 继续循环；最终 return 会流回 sys_wait → syscall_handler，
         * 由 regs->eax = ret 写到用户态。 */
        cur->wait_target   = target;
        cur->wait_deadline = deadline;
        block_current(TASK_STATE_WAITING_CHILD);
        schedule();
    }
}

static int sys_wait(proc_handle_t h, int *status, uint32_t timeout_ms) {
    struct task *cur = get_current_task();
    if (!cur) return EINVAL;

    if (status) {
        if (check_user_range((uint32_t)status, sizeof(int)) < 0) return EFAULT;
    }

    struct task *target = proc_handle_deref(h, PROC_WAIT);
    if (!target) return EINVAL;

    return wait_impl(cur, target, status, timeout_ms);
}

/* ---------- proc_list ---------- */

static int sys_proc_list(uint32_t *user_buf, int max) {
    struct task *cur = get_current_task();
    if (!cur || !user_buf || max <= 0) return EINVAL;
    if (max > PROC_LIST_MAX) max = PROC_LIST_MAX;
    if (check_user_range((uint32_t)user_buf, (uint32_t)max * 4) < 0)
        return EFAULT;

    /* syscall 上下文 IF=0（int 0x80 中断门自动关中断），
     * proc_list_head 不会被时钟中断修改。直接遍历安全。 */
    uint32_t tmp[PROC_LIST_MAX];
    int n = proc_list(tmp, max);
    if (copy_to_user((uint32_t)user_buf, tmp, (uint32_t)n * 4) < 0)
        return EFAULT;
    return n;
}

/* ---------- uname ---------- */

struct uname_buf {
    char sysname[16];
    char release[16];
    char machine[16];
};

static int sys_uname(struct uname_buf *user_buf) {
    if (!user_buf) return EINVAL;
    if (check_user_range((uint32_t)user_buf, sizeof(struct uname_buf)) < 0)
        return EFAULT;

    struct uname_buf u;
    memset(&u, 0, sizeof(u));
    strncpy(u.sysname, "HeliumOS", sizeof(u.sysname) - 1);
    strncpy(u.release, "0.1",     sizeof(u.release) - 1);
    strncpy(u.machine, "i686",    sizeof(u.machine) - 1);

    if (copy_to_user((uint32_t)user_buf, &u, sizeof(u)) < 0)
        return EFAULT;
    return OK;
}

/* ---------- fstat ---------- */

static int sys_fstat(int fd, struct fstat_buf *user_buf) {
    if (!user_buf) return EINVAL;
    if (check_user_range((uint32_t)user_buf, sizeof(struct fstat_buf)) < 0)
        return EFAULT;

    struct fstat_buf tmp;
    int r = fs_fstat(fd, &tmp);
    if (r != OK) return r;
    if (copy_to_user((uint32_t)user_buf, &tmp, sizeof(tmp)) < 0)
        return EFAULT;
    return OK;
}

static int sys_brk(uint32_t new_brk) {
    struct task *cur = get_current_task();
    if (!cur) return EINVAL;

    if (new_brk == 0) return cur->heap_brk;
    if (new_brk < cur->heap_base || new_brk > cur->heap_limit) return EINVAL;

    uint32_t old_brk = cur->heap_brk;
    if (new_brk == old_brk) return 0;

    if (new_brk < old_brk) {
        /* 收缩：unmap 完整落在 [new_brk, old_brk) 内的页并释放物理页。
         * 扩展：不分配——page fault 时按需分配。 */
        for (uint32_t page = (new_brk + 0xFFF) & ~0xFFF;
             page + 0x1000 <= old_brk;
             page += 0x1000) {
            uint32_t phys = vmm_get_phys(cur->pgd, page);
            if (phys) {
                vmm_unmap_user_page(cur->pgd, page);
                pmm_free_page(phys & ~0xFFF);
            }
        }
    }

    cur->heap_brk = new_brk;
    return 0;
}

/* 在 MMAP_BASE..MMAP_END 找 len 字节的空闲区间 */
static uint32_t mmap_find_free(struct task *t, uint32_t len) {
    uint32_t addr = MMAP_BASE;
    while (addr + len <= MMAP_END) {
        int free_here = 1;
        struct vma *prev = NULL;
        for (struct vma *v = t->vma_list; v; prev = v, v = v->next) {
            uint32_t vp = (uint32_t)v;
            if (vp < KERNEL_VIRT_BASE + 0x00100000u ||
                vp >= KERNEL_VIRT_BASE + 0x40000000u || (vp & 3u) ||
                v->start >= v->end) {
                if (prev) prev->next = NULL;
                else t->vma_list = NULL;
                return 0;
            }
            if (v->start < addr + len && v->end > addr) {
                free_here = 0;
                addr = v->end;
                break;
            }
        }
        if (free_here) return addr;
    }
    return 0;
}

static int user_range_overlaps_fb(uint32_t start, uint64_t end) {
    uint64_t fb_start = FB_USER_BASE;
    uint64_t fb_end = fb_start + FB_USER_MAX_SIZE;
    return (uint64_t)start < fb_end && end > fb_start;
}

static uint32_t sys_mmap(uint32_t addr, uint32_t length, uint32_t prot,
                         uint32_t flags, int shm_idx, uint32_t offset) {
    struct task *cur = get_current_task();
    if (!cur) return EINVAL;
    if (length == 0) return EINVAL;
    if (length > 0x10000000) return EINVAL;

    length = (length + 0xFFF) & ~0xFFFu;

    int is_shared = (flags & MAP_SHARED) != 0;
    int is_anon   = (flags & MAP_ANONYMOUS) != 0;

    if (is_shared && is_anon) return EINVAL;   /* 不支持匿名的命名共享 */
    if (is_shared && shm_idx < 0) return EINVAL;

    uint32_t start;
    if (addr != 0) {
        if (addr & 0xFFF) return EINVAL;
        uint64_t end = (uint64_t)addr + length;
        if (addr < USER_SPACE_START || end > (uint64_t)USER_SPACE_END + 1)
            return EINVAL;
        if (user_range_overlaps_fb(addr, end)) return EINVAL;
        start = addr;
    } else {
        start = mmap_find_free(cur, length);
        if (start == 0) return ENOMEM;
    }

    uint32_t vma_flags = VMA_USER;
    if (prot & PROT_READ)  vma_flags |= VMA_READ;
    if (prot & PROT_WRITE) vma_flags |= VMA_WRITE;
    if (prot & PROT_EXEC)  vma_flags |= VMA_EXEC;

    struct shm *s = NULL;

    if (flags & MAP_FILE) {
        /* arg5 传入的是 fs_fd */
        int fd = shm_idx;
        if (fd < 0 || fd >= FS_MAX_HANDLES || !cur->fs_handles[fd].used)
            return EINVAL;
        
        struct fs_handle *h = &cur->fs_handles[fd];
        if (h->obj_type != FS_OBJ_FILE) return EINVAL;

        /* MAP_FILE 的 offset 必须是页对齐；当前 VMA 只按页记录
         * filemap_offset，非对齐值会被静默截断成错误的页。 */
        if (offset & 0xFFFu) return EINVAL;

        uint32_t file_size = h->u.fat32_file.file_size;
        if (file_size == 0 || offset >= file_size) return EINVAL;
        if (file_size - offset < length) length = file_size - offset;
        length = (length + 0xFFF) & ~0xFFFu;

        struct file_mapping *fm = file_map_get(h->vol, h->u.fat32_file.first_cluster, h->u.fat32_file.file_size);
        if (!fm) return ENOMEM;

        int r = vma_insert(cur, start, start + length, vma_flags, VMA_TYPE_FILE, NULL, 0);
        if (r != OK) return r;

        struct vma *v = vma_find(cur, start);
        if (v) {
            v->filemap = fm;
            v->filemap_offset = offset / 4096;  /* 字节转页 */
            file_map_ref(fm);
        }
        return start;
    }

    if (is_shared) {
        s = shm_at(shm_idx);
        if (!s) return EINVAL;
        if (length > s->num_pages * 0x1000) return EINVAL;
    }

    int r = vma_insert(cur, start, start + length, vma_flags,
                       VMA_TYPE_MMAP, s, 0);
    if (r != OK) return (uint32_t)r;

    return start;
}

static int sys_munmap(uint32_t addr, uint32_t length) {
    struct task *cur = get_current_task();
    if (!cur) return EINVAL;
    if (addr == 0 || (addr & 0xFFF)) return EINVAL;
    if (length == 0) return EINVAL;

    uint64_t aligned_len = ((uint64_t)length + 0xFFFu) & ~0xFFFULL;
    if (addr < USER_SPACE_START ||
        (uint64_t)addr + aligned_len > (uint64_t)USER_SPACE_END + 1)
        return EINVAL;
    length = (uint32_t)aligned_len;
    uint32_t end = addr + length;

    /* 先 unmap 物理页（已映射的） */
    for (uint32_t page = addr; page < end; page += 0x1000) {
        uint32_t phys = vmm_get_phys(cur->pgd, page);
        if (phys) {
            struct vma *v = vma_find(cur, page);
            /* 共享页由 shm 对象管理，不释放；只解映射。
             * VMA 链表损坏时按共享页保守处理，避免错误释放物理页。 */
            int is_shared = (!v || v->shm);
            vmm_unmap_user_page(cur->pgd, page);
            if (!is_shared) pmm_free_page(phys & ~0xFFF);
        }
    }

    vma_remove_range(cur, addr, end);
    return OK;
}

static int sys_spawn(const char *path, char *const argv[], void *params_user) {
    struct task *parent = get_current_task();
    if (!parent) return EINVAL;

    char path_buf[PATH_MAX_LEN];
    if (strncpy_from_user(path_buf, path, sizeof(path_buf)) < 0)
        return EFAULT;

    /* 解析 params */
    int redir_in = SPAWN_FD_INHERIT;
    int redir_out = SPAWN_FD_INHERIT;
    int redir_err = SPAWN_FD_INHERIT;
    int redir_in_pipe = -1;
    int redir_out_pipe = -1;
    int redir_err_pipe = -1;
    int redir_in_pty = -1;
    int redir_out_pty = -1;
    int redir_err_pty = -1;
    uint32_t envp_user = 0;
    uint32_t child_class = 0;
    uint32_t child_caps  = 0;
    uint32_t req_uid = SPAWN_CRED_INHERIT;
    uint32_t req_gid = SPAWN_CRED_INHERIT;
    uint32_t req_groups = 0;
    uint32_t req_ngroups = 0;
    uint32_t inherit_count = 0;
    int32_t  inherit_from[SPAWN_INHERIT_MAX];
    int32_t  inherit_to[SPAWN_INHERIT_MAX];
    uint32_t req_session = 0;
    int32_t  req_token = 0;      /* 兼容旧调用方：默认继承 slot 0 */
    for (int i = 0; i < SPAWN_INHERIT_MAX; i++) {
        inherit_from[i] = -1;
        inherit_to[i] = -1;
    }

    if (params_user) {
        struct spawn_params p;
        /* 旧版 spawn_params 可能只覆盖前几个字段。先填入安全默认值，
         * 再拷贝用户提供的部分，避免缺省字段变成 fd 0。 */
        memset(&p, 0, sizeof(p));
        p.in_fd = SPAWN_FD_INHERIT;
        p.out_fd = SPAWN_FD_INHERIT;
        p.err_fd = SPAWN_FD_INHERIT;
        p.in_pipe = p.out_pipe = p.err_pipe = -1;
        p.in_pty = p.out_pty = p.err_pty = -1;
        p.child_uid = SPAWN_CRED_INHERIT;
        p.child_gid = SPAWN_CRED_INHERIT;
        if (check_user_range((uint32_t)params_user, sizeof(uint32_t)) < 0)
            return EFAULT;
        uint32_t user_size;
        if (copy_from_user(&user_size, (uint32_t)params_user, sizeof(uint32_t)) < 0)
            return EFAULT;
        if (user_size < sizeof(uint32_t)) return EINVAL;
        uint32_t to_copy = user_size < sizeof(p) ? user_size : sizeof(p);
        if (copy_from_user(&p, (uint32_t)params_user, to_copy) < 0)
            return EFAULT;

        redir_in  = p.in_fd;
        redir_out = p.out_fd;
        redir_err = p.err_fd;
        redir_in_pipe  = p.in_pipe;
        redir_out_pipe = p.out_pipe;
        redir_err_pipe = p.err_pipe;
        redir_in_pty  = p.in_pty;
        redir_out_pty = p.out_pty;
        redir_err_pty = p.err_pty;
        envp_user = p.envp;

        /* child_class / child_caps 只在新版本结构体里 */
        if (to_copy >= (uint32_t)(offsetof(struct spawn_params, child_class) + 4)) {
            child_class = p.child_class;
            child_caps  = p.child_caps;
        }
        if (child_class > CLASS_SERVICE) child_class = CLASS_USER;
        if (child_class == CLASS_KERNEL) child_class = CLASS_USER;   /* 用户不能创建 KERNEL */

        if (to_copy >= (uint32_t)(offsetof(struct spawn_params, child_ngroups) + 4)) {
            req_uid = p.child_uid;
            req_gid = p.child_gid;
            req_groups = p.child_groups;
            req_ngroups = p.child_ngroups;
            /* 兼容旧调用方：结构体被 memset 0 时不应被理解为“切换到 root”，
             * 0 与 0xFFFFFFFF 都表示继承父进程凭证。 */
            if (req_uid == 0) req_uid = SPAWN_CRED_INHERIT;
            if (req_gid == 0) req_gid = SPAWN_CRED_INHERIT;
        }

        /* 精确句柄继承：结构体尾部，旧调用方不会覆盖到这里。 */
        if (to_copy >= (uint32_t)(offsetof(struct spawn_params, inherit_from) + 4)) {
            uint32_t cnt = p.inherit_count;
            if (cnt > SPAWN_INHERIT_MAX) cnt = SPAWN_INHERIT_MAX;
            for (uint32_t i = 0; i < cnt; i++) {
                uint32_t need = (uint32_t)(offsetof(struct spawn_params,
                                                    inherit_to) + (i + 1) * 4);
                if (to_copy < need) { cnt = i; break; }
                inherit_from[i] = p.inherit_from[i];
                inherit_to[i] = p.inherit_to[i];
            }
            inherit_count = cnt;
        }
        if (to_copy >= (uint32_t)(offsetof(struct spawn_params, child_session) + 4))
            req_session = p.child_session;
        if (to_copy >= (uint32_t)(offsetof(struct spawn_params, spawn_token) + 4))
            req_token = p.spawn_token;
    }

    /* 权限检查：特权子进程需要 CAP_SPAWN_SYS */
    if ((child_class != CLASS_USER || child_caps != 0) &&
        !(parent->caps & CAP_SPAWN_SYS)) {
        return EPERM;
    }

    /* 凭证覆盖只能由 root 发起 */
    if ((req_uid != SPAWN_CRED_INHERIT || req_gid != SPAWN_CRED_INHERIT ||
         req_ngroups != 0) && parent->euid != 0) {
        return EPERM;
    }

    /* 会话归属：跨会话 fork 只允许 root（init）发起，防止进程
     * 通过伪造 session 字段逃避“注销时清理会话进程”。 */
    uint32_t child_session = parent->session_id;
    if (req_session && req_session != parent->session_id) {
        if (parent->euid != 0) return EPERM;
        child_session = req_session;
    }

    /* 执行权限（VFS 层检查）；同时取文件属主与 setuid/setgid 位 */
    uint16_t file_uid = 0, file_gid = 0, file_mode = 0;
    int exec_rc = vfs_check_exec(path_buf, &file_uid, &file_gid, &file_mode);
    if (exec_rc != OK) return exec_rc;

    /* 计算子进程凭证：有登录令牌时从令牌派生，否则继承父进程；
     * 再应用 spawn 覆盖与文件 setuid/setgid 位。
     * 注意：令牌句柄不会复制给子进程（只有凭证派生），因此默认
     * req_token=0 在父进程不再持有槽 0 令牌时会回退为继承父进程凭证。 */
    struct task_cred tc;
    memset(&tc, 0, sizeof(tc));
    struct login_token *inherit_token = NULL;
    if (req_token < 0) {
        inherit_token = NULL;             /* 显式不继承令牌 */
    } else if (req_token == 0) {
        if (parent->token_handles[0].used)
            inherit_token = parent->token_handles[0].token;
    } else {
        if (req_token >= TOKEN_HANDLES_MAX) return EINVAL;
        inherit_token = token_handle_get(parent, req_token);
        if (!inherit_token) return EINVAL;
    }
    if (inherit_token) {
        tc.uid  = inherit_token->uid;
        tc.gid  = inherit_token->gid;
        tc.euid = inherit_token->uid;
        tc.egid = inherit_token->gid;
        tc.ngroups = inherit_token->ngroups;
        if (tc.ngroups > TASK_GROUPS_MAX) tc.ngroups = TASK_GROUPS_MAX;
        for (int i = 0; i < TASK_GROUPS_MAX; i++)
            tc.groups[i] = inherit_token->groups[i];
    } else {
        tc.uid  = parent->uid;
        tc.gid  = parent->gid;
        tc.euid = parent->euid;
        tc.egid = parent->egid;
        tc.ngroups = parent->ngroups;
        if (tc.ngroups > TASK_GROUPS_MAX) tc.ngroups = TASK_GROUPS_MAX;
        for (int i = 0; i < TASK_GROUPS_MAX; i++) tc.groups[i] = parent->groups[i];
    }

    if (req_uid != SPAWN_CRED_INHERIT) {
        tc.uid = tc.euid = (uint16_t)req_uid;
    }
    if (req_gid != SPAWN_CRED_INHERIT) {
        tc.gid = tc.egid = (uint16_t)req_gid;
        tc.ngroups = 1;
        tc.groups[0] = (uint16_t)req_gid;
    }
    if (req_ngroups) {
        if (req_ngroups > TASK_GROUPS_MAX) req_ngroups = TASK_GROUPS_MAX;
        if (check_user_range(req_groups, req_ngroups * sizeof(uint16_t)) < 0)
            return EFAULT;
        tc.ngroups = (uint8_t)req_ngroups;
        for (uint32_t i = 0; i < req_ngroups; i++) {
            uint16_t g = 0;
            if (copy_from_user(&g, req_groups + i * 2, sizeof(g)) < 0)
                return EFAULT;
            tc.groups[i] = g;
        }
    }
    if (file_mode & VFS_S_ISUID) tc.euid = file_uid;
    if (file_mode & VFS_S_ISGID) tc.egid = file_gid;

    /* 拷贝 argv */
    char *k_argv[ARGV_MAX];
    int argc = 0;
    int ret = 0;

    if (argv) {
        for (int i = 0; i < ARGV_MAX; i++) {
            if (check_user_range((uint32_t)(argv + i), sizeof(char*)) < 0) {
                ret = EFAULT;
                goto cleanup;
            }
            char *u_arg = argv[i];
            if (!u_arg) break;
            char *k_arg = kmalloc(ARG_MAX);
            if (!k_arg) { ret = ENOMEM; goto cleanup; }
            if (strncpy_from_user(k_arg, u_arg, ARG_MAX) < 0) {
                kfree(k_arg);
                ret = EFAULT;
                goto cleanup;
            }
            k_argv[argc++] = k_arg;
        }
    }

    /* 拷贝 envp */
    char *k_envp[ENVP_MAX];
    int envc = 0;

    if (envp_user) {
        for (int i = 0; i < ENVP_MAX; i++) {
            uint32_t entry_addr = envp_user + i * 4;
            if (check_user_range(entry_addr, sizeof(char*)) < 0) break;
            char *u_env;
            if (copy_from_user(&u_env, entry_addr, sizeof(u_env)) < 0) break;
            if (!u_env) break;
            char *k_env = kmalloc(ENV_MAX);
            if (!k_env) break;
            if (strncpy_from_user(k_env, u_env, ENV_MAX) < 0) {
                kfree(k_env);
                break;
            }
            k_envp[envc++] = k_env;
        }
    }

    uint32_t *pgd_child = vmm_create_process_page_directory();
    if (!pgd_child) { ret = ENOMEM; goto cleanup; }

    struct resolved_path rp;
    int rr = resolve_path(path_buf, &rp);
    if (rr != OK) {
        vmm_free_process_address_space(pgd_child, NULL);
        ret = rr;
        goto cleanup;
    }

    struct fat32_volume *vol = (struct fat32_volume*)rp.vol->fs_private;
    if (!vol) {
        vmm_free_process_address_space(pgd_child, NULL);
        ret = ENOENT;
        goto cleanup;
    }

    uint32_t entry = load_elf_from_disk(vol, rp.path, pgd_child);
    if (!entry) {
        vmm_free_process_address_space(pgd_child, NULL);
        ret = ENOEXEC;
        goto cleanup;
    }

    struct task *child = task_create(entry, pgd_child, argc, k_argv,
                                     envc, k_envp,
                                     redir_in, redir_out, redir_err,
                                     redir_in_pipe, redir_out_pipe, redir_err_pipe,
                                     redir_in_pty, redir_out_pty, redir_err_pty,
                                     (uint8_t)child_class, child_caps, &tc,
                                     child_session);
    if (!child) {
        vmm_free_process_address_space(pgd_child, NULL);
        ret = ENOMEM;
        goto cleanup;
    }

    if (child) {
        const char *img = path_buf;
        for (const char *p = path_buf; *p; p++)
            if (*p == '\\' || *p == '/') img = p + 1;
        strncpy(child->image, img, sizeof(child->image) - 1);
        child->image[sizeof(child->image) - 1] = '\0';
    }

    /* 精确句柄继承（认证通道等）。目标槽位必须是空闲的，否则拒绝
     * 启动而不是覆盖子进程已有的重定向句柄。 */
    for (uint32_t i = 0; i < inherit_count; i++) {
        if (ipc_dup_handle_at(parent, inherit_from[i], child,
                              inherit_to[i]) < 0) {
            /* 子进程尚未运行过，直接回收：释放已安装的句柄、令牌，
             * 从就绪队列摘除并释放 PCB。 */
            remove_task_from_queue(&ready_queue_head, &ready_queue_tail, child);
            ipc_release_all(child);
            token_release_all(child);
            child->zombie = 1;
            proc_unref(child);
            ret = EINVAL;
            goto cleanup;
        }
    }

    proc_handle_t h = proc_handle_alloc(child, PROC_ALL);
    if (h < 0) {
        remove_task_from_queue(&ready_queue_head, &ready_queue_tail, child);
        ipc_release_all(child);
        token_release_all(child);
        child->zombie = 1;
        proc_unref(child);
        ret = ENOMEM;
        goto cleanup;
    }

    /* HeliumOS 特殊性：spawn 返回 handle 而非 pid。
     * 通过 spawn_params.out_pid 回传 pid——term / shell 需要它来设置 pty 前台。 */
    if (params_user) {
        struct spawn_params p_out;
        if (copy_from_user(&p_out, (uint32_t)params_user, sizeof(p_out)) == 0) {
            p_out.out_pid = child->pid;
            copy_to_user((uint32_t)params_user, &p_out, sizeof(p_out));
        }
    }

    for (int i = 0; i < argc; i++) kfree(k_argv[i]);
    for (int i = 0; i < envc; i++) kfree(k_envp[i]);
    return h;

cleanup:
    for (int i = 0; i < argc; i++) kfree(k_argv[i]);
    for (int i = 0; i < envc; i++) kfree(k_envp[i]);
    return ret;
}

/* kill(handle, sig)
 *   handle == 0 表示发给自己
 *   sig == SIGKILL：立即终止（不允许自杀）
 *   其他 sig：进入 pending，唤醒阻塞中的目标 */
static int sys_kill(proc_handle_t h, int sig) {
    struct task *cur = get_current_task();
    if (!cur) return EINVAL;

    if (sig < 1 || sig > 31) return EINVAL;

    struct task *target;
    if (h == -1) {
        target = cur;    /* 发给自己 */
    } else {
        target = proc_handle_deref(h, PROC_TERMINATE);
        if (!target) return EINVAL;
    }

    if (target->zombie) return EINVAL;

    if (sig == SIGKILL) {
        if (target == cur) return EPERM;   /* 自杀用 exit */
        task_terminate(target, 128 + SIGKILL);
        proc_unref(target);
        return OK;
    }

    /* 其他：进 pending */
    target->pending_signals |= (1u << sig);

    /* 唤醒阻塞中的目标——让它尽快返回 EINTR 或处理信号 */
    if (target->state == TASK_STATE_SLEEPING ||
        target->state == TASK_STATE_WAITING_CHILD) {
        remove_task_from_queue(&blocked_list_head, &blocked_list_tail, target);
        target->state = TASK_STATE_READY;
        enqueue_task(&ready_queue_head, &ready_queue_tail, target);
    }
    return OK;
}

static int sys_process_close(proc_handle_t h) {
    struct task *cur = get_current_task();
    if (!cur) return EINVAL;
    if (h < 0 || h >= PROC_MAX_HANDLES) return EINVAL;
    if (!cur->proc_handles[h].used) return EINVAL;

    struct task *target = cur->proc_handles[h].task;
    cur->proc_handles[h].used = 0;
    cur->proc_handles[h].access = 0;
    cur->proc_handles[h].task = NULL;

    proc_unref(target);
    return OK;
}

static int sys_proc_query(uint32_t pid, struct proc_info *user_out) {
    if (!user_out) return EINVAL;
    if (check_user_range((uint32_t)user_out, sizeof(struct proc_info)) < 0)
        return EFAULT;

    struct task *t = proc_find_by_pid(pid);
    if (!t || t->zombie) return ENOENT;

    struct proc_info info;
    memset(&info, 0, sizeof(info));
    info.pid = t->pid;
    info.creator_pid = t->creator_pid;
    info.entry_point = t->entry_point;
    info.state = (uint8_t)t->state;
    info.class = t->class;
    info.caps = t->caps;
    info.uid = t->uid;
    info.euid = t->euid;
    info.gid = t->gid;
    info.egid = t->egid;
    info.session_id = t->session_id;
    info.tgid = t->tgid;
    info.tid = t->tid;
    info.thread_count = proc_count_threads(t->tgid);
    if (info.thread_count == 0) info.thread_count = 1;
    strncpy(info.image, t->image, sizeof(info.image) - 1);
    info.image[sizeof(info.image) - 1] = '\0';

    if (copy_to_user((uint32_t)user_out, &info, sizeof(info)) < 0)
        return EFAULT;
    return OK;
}

/* ========== 登录令牌系统调用 ========== */

/* 认证服务签发令牌。仅持有 CAP_AUTH_SERVICE 的进程可调用。
 * 返回本进程持有的令牌句柄（>= 0）。 */
static int sys_auth_issue(uint32_t uid, uint32_t gid,
                          uint32_t groups_user, uint32_t ngroups) {
    struct task *cur = get_current_task();
    if (!cur) return EINVAL;
    if (!(cur->caps & CAP_AUTH_SERVICE)) return EPERM;
    if (uid > 0xFFFFu || gid > 0xFFFFu) return EINVAL;
    if (ngroups > TOKEN_GROUPS_MAX) ngroups = TOKEN_GROUPS_MAX;

    uint16_t groups[TOKEN_GROUPS_MAX];
    for (int i = 0; i < TOKEN_GROUPS_MAX; i++) groups[i] = 0;
    if (ngroups) {
        if (check_user_range(groups_user, ngroups * sizeof(uint16_t)) < 0)
            return EFAULT;
        if (copy_from_user(groups, groups_user,
                           ngroups * sizeof(uint16_t)) < 0)
            return EFAULT;
    }

    struct login_token *tok = token_create((uint16_t)uid, (uint16_t)gid,
                                           groups, (uint8_t)ngroups);
    if (!tok) return ENOSPC;

    int h = token_handle_install(cur, tok);
    token_unref(tok);              /* 句柄持有唯一引用 */
    return h < 0 ? ENOSPC : h;
}

/* 把令牌句柄复制给另一个进程（例如 AUTH -> LOGON，LOGON -> init）。
 * 返回目标进程中的句柄号。
 *
 * 权限规则：
 *   - CAP_AUTH_SERVICE（认证服务）或 root 可把自持令牌授予目标进程；
 *   - 其它进程只允许把令牌交给 init（PID 1 且 euid==0），用于 LOGON
 *     把刚认证得到的令牌转交给 init 创建会话；
 *   - 对非特权调用者的同一令牌转交幂等（已安装则返回现有槽位），
 *     且不能再向任意目标 PID 扩散或反复占用 init 的令牌槽。
 */
static int sys_token_grant(int h, uint32_t target_pid) {
    struct task *cur = get_current_task();
    if (!cur) return EINVAL;

    struct login_token *tok = token_handle_get(cur, h);
    if (!tok) return EINVAL;

    struct task *target = proc_find_by_pid(target_pid);
    if (!target || target->zombie) return ENOENT;

    int privileged = ((cur->caps & CAP_AUTH_SERVICE) != 0) || cur->euid == 0;
    if (!privileged) {
        if (target_pid != 1 || target->euid != 0) return EPERM;
        for (int i = 0; i < TOKEN_HANDLES_MAX; i++) {
            if (target->token_handles[i].used &&
                target->token_handles[i].token == tok)
                return i;
        }
    }

    int slot = token_handle_install(target, tok);
    return slot < 0 ? ENOSPC : slot;
}

static int sys_token_close(int h) {
    struct task *cur = get_current_task();
    if (!cur) return EINVAL;
    return token_handle_close(cur, h) < 0 ? EINVAL : OK;
}

/* ========== 登录会话 ========== */

static uint32_t g_next_session_id = 1;

/* 创建会话，返回非 0 session_id。仅 root（init）可调用。 */
static int sys_session_create(void) {
    struct task *cur = get_current_task();
    if (!cur) return EINVAL;
    if (cur->euid != 0) return EPERM;

    uint32_t id = g_next_session_id++;
    if (id == 0) id = g_next_session_id++;   /* 0 保留给系统会话 */
    return (int)id;
}

/* 物理内存统计：用于任务管理器“内存使用率”。 */
static int sys_mem_info(struct mem_info *user_out) {
    if (!user_out) return EINVAL;
    if (check_user_range((uint32_t)user_out, sizeof(struct mem_info)) < 0)
        return EFAULT;

    uint32_t total_pages = pmm_get_total_count();
    uint32_t free_pages = pmm_get_free_count();
    struct mem_info mi;
    mi.total_kb = total_pages * 4u;
    mi.free_kb = free_pages * 4u;
    mi.used_kb = (total_pages - free_pages) * 4u;
    mi.reserved = 0;
    if (copy_to_user((uint32_t)user_out, &mi, sizeof(mi)) < 0)
        return EFAULT;
    return OK;
}

/* 在当前进程的线程组内创建线程。 */
static int sys_thread_create(uint32_t entry, uint32_t stack, uint32_t arg) {
    struct task *cur = get_current_task();
    if (!cur) return EINVAL;
    if (!entry || stack < 0x1000) return EINVAL;
    if (stack > USER_SPACE_END) return EINVAL;

    struct task *t = task_create_thread(entry, stack, arg);
    if (!t) return ENOMEM;
    return (int)t->tid;
}



/* 结束会话：终止所有属于该会话的进程（含桌面及其子进程）。 */
static int sys_session_kill(uint32_t sid) {
    struct task *cur = get_current_task();
    if (!cur) return EINVAL;
    if (cur->euid != 0) return EPERM;
    if (sid == 0) return EINVAL;

    uint32_t pids[128];
    int n = proc_list(pids, 128);
    int killed = 0;
    for (int i = 0; i < n; i++) {
        struct task *t = proc_find_by_pid(pids[i]);
        if (!t || t->zombie || t == cur) continue;
        if (t->session_id != sid) continue;
        task_terminate(t, 128 + SIGKILL);
        proc_unref(t);
        killed++;
    }
    return killed;
}

static int sys_proc_stats(uint32_t pid, struct proc_stats *user_out) {
    if (!user_out) return EINVAL;
    if (check_user_range((uint32_t)user_out, sizeof(struct proc_stats)) < 0)
        return EFAULT;

    struct task *t = proc_find_by_pid(pid);
    if (!t || t->zombie) return ENOENT;

    struct proc_stats stats;
    memset(&stats, 0, sizeof(stats));
    stats.cpu_ticks = t->cpu_ticks;
    stats.sample_ticks = get_ticks();
    stats.resident_pages = vmm_count_user_pages(t->pgd);
    stats.memory_complete = 1;

    if (copy_to_user((uint32_t)user_out, &stats, sizeof(stats)) < 0)
        return EFAULT;
    return OK;
}

/* 打开一个进程，获得 handle。access 是 PROC_* 掩码。 */
static int sys_proc_open(uint32_t pid, uint8_t access) {
    struct task *cur = get_current_task();
    if (!cur) return EINVAL;
    if (access == 0 || (access & ~PROC_ALL)) return EINVAL;

    struct task *target = proc_find_by_pid(pid);
    if (!target) return ENOENT;
    if (target->zombie) return ENOENT;

    return proc_handle_alloc(target, access);
}

static int sys_sleep(uint32_t ms) {
    struct task *cur = get_current_task();
    if (!cur) return EINVAL;
    if (ms == 0) return 0;

    cur->sleep_ticks = ms;
    block_current(TASK_STATE_SLEEPING);
    schedule();

    /* 被信号打断 */
    if (cur->pending_signals & ~cur->blocked_signals) {
        return EINTR;
    }
    return 0;
}



static int sys_input_poll(struct input_event *user_buf) {
    struct task *cur = get_current_task();
    if (!cur) return EINVAL;
    if (!user_buf) return EINVAL;
    if (check_user_range((uint32_t)user_buf, sizeof(struct input_event)) < 0)
        return EFAULT;

    uint32_t owner = input_keyboard_owner();
    if (owner != 0 && owner != cur->pid) return EPERM;

    struct input_event ev;
    if (input_poll(&ev) < 0) return EAGAIN;
    if (copy_to_user((uint32_t)user_buf, &ev, sizeof(ev)) < 0)
        return EFAULT;
    return OK;
}

static int sys_input_claim(void) {
    struct task *cur = get_current_task();
    if (!cur) return EINVAL;
    if (!(cur->caps & CAP_DISPLAY)) return EPERM;

    uint32_t owner = input_keyboard_owner();
    if (owner != 0 && owner != cur->pid) return EBUSY;
    input_claim_keyboard(cur->pid);
    return OK;
}

/* ---------- 网络配置 ---------- */

struct net_if_info {
    uint32_t ip, mask, gw, broadcast;
    uint8_t  mac[6];
    uint8_t  reserved[2];
};

static int sys_net_set_if(uint32_t ip, uint32_t mask, uint32_t gw) {
    struct task *cur = get_current_task();
    if (!cur) return EINVAL;
    net_set_if(ip, mask, gw);
    return OK;
}

static int sys_net_get_if(struct net_if_info *out) {
    if (!out) return EINVAL;
    if (check_user_range((uint32_t)out, sizeof(struct net_if_info)) < 0)
        return EFAULT;

    struct net_if_info info;
    info.ip = net_get_ip();
    info.mask = net_get_mask();
    info.gw = net_get_gw();
    info.broadcast = info.ip | ~info.mask;

    const uint8_t *mac = net_local_mac();
    memcpy(info.mac, mac, 6);
    info.reserved[0] = info.reserved[1] = 0;

    if (copy_to_user((uint32_t)out, &info, sizeof(info)) < 0)
        return EFAULT;
    return OK;
}

static int sys_net_set_dns(uint32_t dns) {
    struct task *cur = get_current_task();
    if (!cur) return EINVAL;
    net_set_dns(dns);
    return OK;
}

static int sys_fb_map(struct fb_user_info *user_buf) {
    struct task *cur = get_current_task();
    if (!cur || !cur->pgd) return EINVAL;
    if (!(cur->caps & CAP_MMIO)) return EPERM;
    if (!user_buf) return EINVAL;
    if (check_user_range((uint32_t)user_buf, sizeof(struct fb_user_info)) < 0)
        return EFAULT;

    struct fb_info *fb = fb_get();
    if (!fb || !fb->valid) return ENOSYS;

    uint32_t fb_phys = (uint32_t)fb->phys;
    uint32_t fb_size = fb->pitch * fb->height;
    if (fb_size > FB_USER_MAX_SIZE) return ENOSPC;
    uint32_t pages   = (fb_size + 0xFFF) / 0x1000;

    for (uint32_t i = 0; i < pages; i++) {
        uint32_t vaddr = FB_USER_BASE + i * 0x1000;
        uint32_t paddr = (fb_phys & ~0xFFF) + i * 0x1000;

        if (!vmm_get_phys(cur->pgd, vaddr)) {
            vmm_map_user_page(cur->pgd, vaddr, paddr,
                              PTE_WRITE | PTE_USER);
        }
    }

    struct fb_user_info info = {
        .width  = fb->width,
        .height = fb->height,
        .pitch  = fb->pitch,
        .bpp    = fb->bpp,
        .addr   = FB_USER_BASE,
        .flags  = (fb->flags & FB_INFO_DIRECT) ? FB_USER_DIRECT : 0,
    };
    if (copy_to_user((uint32_t)user_buf, &info, sizeof(info)) < 0)
        return EFAULT;
    kprintf("[FB] mapped pid=%u %ux%u flags=0x%x\n",
            cur->pid, info.width, info.height, info.flags);
    return OK;
}

static int sys_fb_claim(void) {
    struct task *cur = get_current_task();
    if (!cur) return EINVAL;
    if (!(cur->caps & CAP_DISPLAY)) return EPERM;

    uint32_t owner = display_get_owner();
    if (owner != 0 && owner != cur->pid) return EBUSY;
    display_set_owner(cur->pid);
    kprintf("[FB] claimed by pid=%u\n", cur->pid);
    return OK;
}

static int sys_fb_cursor_hide(void) {
    struct task *cur = get_current_task();
    if (!cur) return EINVAL;
    if (!(cur->caps & CAP_DISPLAY)) return EPERM;
    if (display_get_owner() != cur->pid) return EPERM;
    display_cursor_hide();
    return OK;
}

static int sys_fb_cursor_sync(void) {
    struct task *cur = get_current_task();
    if (!cur) return EINVAL;
    if (!(cur->caps & CAP_DISPLAY)) return EPERM;
    if (display_get_owner() != cur->pid) return EPERM;
    display_cursor_sync();
    return OK;
}

/* 将 WM 合成后的脏矩形提交给 virtio-gpu；VBE 模式下为无操作。 */
static int sys_fb_flush(uint32_t x0, uint32_t y0, uint32_t packed) {
    struct task *cur = get_current_task();
    if (!cur) return EINVAL;
    if (!(cur->caps & CAP_DISPLAY)) return EPERM;
    if (display_get_owner() != cur->pid) return EPERM;
    int x1 = (int)(packed >> 16);
    int y1 = (int)(packed & 0xFFFF);
    virtio_gpu_flush_rect((int)x0, (int)y0, x1, y1);
    return OK;
}

/* 批量提交脏矩形：每项 4 个 int（x0,y0,x1,y1），最多 16 项。 */
static int sys_fb_flush_rects(uint32_t uptr, int n) {
    struct task *cur = get_current_task();
    if (!cur) return EINVAL;
    if (!(cur->caps & CAP_DISPLAY)) return EPERM;
    if (display_get_owner() != cur->pid) return EPERM;
    if (n <= 0 || n > 16) return EINVAL;
    if (check_user_range(uptr, (uint32_t)n * 16) < 0) return EFAULT;

    int rects[16 * 4];
    if (copy_from_user(rects, uptr, (uint32_t)n * 16) < 0) return EFAULT;
    virtio_gpu_flush_rects(rects, n);
    return OK;
}

/* 查询 fd 是否可读。当前只支持 fd = 0。
 * 返回：> 0 可读字节数（估计），0 不可读，< 0 错误。 */
static int sys_fd_avail(int fd) {
    if (fd != 0) return EINVAL;

    struct task *cur = get_current_task();
    if (!cur) return EINVAL;

    switch (cur->stdin_slot.type) {
        case IO_SLOT_PIPE_READ: {
            int h = cur->stdin_slot.fd;
            if (h < 0 || h >= IPC_MAX_HANDLES) return EINVAL;
            if (!cur->ipc_handles[h].used) return EINVAL;
            struct pipe *p = cur->ipc_handles[h].pipe;
            if (!p) return EINVAL;
            return (int)p->count;
        }
        case IO_SLOT_PTY_MASTER:
        case IO_SLOT_PTY_SLAVE: {
            int h = cur->stdin_slot.fd;
            if (h < 0 || h >= PTY_MAX_HANDLES) return EINVAL;
            if (!cur->pty_handles[h].used) return EINVAL;
            return sys_pty_avail(h);
        }
        case IO_SLOT_FILE:
            return 1;   /* 文件总是可读 */
        case IO_SLOT_NULL:
            return 1;   /* 返回 0（EOF），但"可读" */
        case IO_SLOT_DEFAULT:
            return 0;
        default:
            return EINVAL;
    }
}

/* 系统调用分发器 */
void syscall_handler(struct registers *regs) {
    uint32_t syscall_no = regs->eax;
    uint32_t arg1 = regs->ebx;
    uint32_t arg2 = regs->ecx;
    uint32_t arg3 = regs->edx;
    uint32_t arg4 = regs->esi;
    uint32_t arg5 = regs->edi;
    uint32_t arg6 = regs->ebp;

    int32_t ret = 0;

    switch (syscall_no) {
        case SYS_WRITE:
            ret = sys_write((int)arg1, (const char*)arg2, (uint32_t)arg3);
            break;
        case SYS_READ:
            ret = sys_read((int)arg1, (char*)arg2, (uint32_t)arg3);
            break;
        case SYS_EXIT:
            sys_exit((int)arg1);
            break;
        case SYS_GETPID:
            ret = get_current_task()->pid;
            break;
        case SYS_GETPPID:
            ret = (int)get_current_task()->creator_pid;
            break;
        case SYS_PROC_LIST:
            ret = sys_proc_list((uint32_t*)arg1, (int)arg2);
            break;
        case SYS_BRK:
            ret = sys_brk(arg1);
            break;
        case SYS_MMAP:
            ret = (int)sys_mmap(arg1, arg2, arg3, arg4, (int)arg5, arg6);
            break;
        case SYS_MUNMAP:
            ret = sys_munmap(arg1, arg2);
            break;
        case SYS_SHM_OPEN:
            ret = sys_shm_open((const char*)arg1, arg2, (int)arg3);
            break;
        case SYS_SHM_UNLINK:
            ret = sys_shm_unlink((const char*)arg1);
            break;
        case SYS_SPAWN:
            ret = sys_spawn((const char*)arg1, (char *const*)arg2, (void*)arg3);
            break;
        case SYS_SLEEP:
            ret = sys_sleep(arg1);
            break;
        case SYS_WAIT:
            ret = sys_wait((proc_handle_t)arg1, (int*)arg2, arg3);
            break;
        case SYS_KILL:
            ret = sys_kill((proc_handle_t)arg1, (int)arg2);
            break;
        case SYS_PROC_CLOSE:
            ret = sys_process_close((proc_handle_t)arg1);
            break;
        case SYS_PROC_OPEN:
            ret = sys_proc_open((uint32_t)arg1, (uint8_t)arg2);
            break;
        case SYS_AUTH_ISSUE:
            ret = sys_auth_issue(arg1, arg2, arg3, arg4);
            break;
        case SYS_TOKEN_GRANT:
            ret = sys_token_grant((int)arg1, arg2);
            break;
        case SYS_TOKEN_CLOSE:
            ret = sys_token_close((int)arg1);
            break;
        case SYS_SESSION_CREATE:
            ret = sys_session_create();
            break;
        case SYS_SESSION_KILL:
            ret = sys_session_kill(arg1);
            break;
        case SYS_MEM_INFO:
            ret = sys_mem_info((struct mem_info*)arg1);
            break;
        case SYS_THREAD_CREATE:
            ret = sys_thread_create(arg1, arg2, arg3);
            break;
        case SYS_PROC_QUERY:
            ret = sys_proc_query(arg1, (struct proc_info*)arg2);
            break;
        case SYS_PROC_STATS:
            ret = sys_proc_stats(arg1, (struct proc_stats*)arg2);
            break;
        case SYS_AUDIO_SET_VOLUME:
            audio_set_volume((int)arg1);
            ret = 0;
            break;
        case SYS_AUDIO_GET_VOLUME:
            ret = audio_get_volume();
            break;
        case SYS_AUDIO_PLAY_WAV:
            ret = audio_play_wav(arg1, arg2);
            break;
        
        case SYS_SIGACTION:
            ret = sys_sigaction((int)arg1, (void*)arg2, (void*)arg3);
            break;
        case SYS_SIGPROCMASK:
            ret = sys_sigprocmask((int)arg1, (uint32_t*)arg2, (uint32_t*)arg3);
            break;
        case SYS_SIGRETURN:
            sys_sigreturn(regs);
            return;   /* 跳过 regs->eax = ret */

        

        case SYS_PIPE:
            ret = sys_pipe((int*)arg1);
            break;
        case SYS_PIPE_READ:
            ret = sys_pipe_read((int)arg1, (void*)arg2, (uint32_t)arg3);
            break;
        case SYS_PIPE_WRITE:
            ret = sys_pipe_write((int)arg1, (const void*)arg2, (uint32_t)arg3);
            break;
        case SYS_IPC_CLOSE:
            ret = sys_ipc_close((int)arg1);
            break;
        case SYS_PIPE_NAMED:
            ret = sys_pipe_named((const char*)arg1, (int*)arg2);
            break;
        case SYS_PIPE_OPEN:
            ret = sys_pipe_open((const char*)arg1, (int)arg2);
            break;
        case SYS_PIPE_UNLINK:
            ret = sys_pipe_unlink((const char*)arg1);
            break;
        case SYS_PIPE_AVAIL:
            ret = sys_pipe_avail((int)arg1);
            break;
        


                /* ---------- 文件系统 ---------- */
        case SYS_FS_OPEN: {
            char path_buf[PATH_MAX_LEN];
            if (strncpy_from_user(path_buf, (const char*)arg1, sizeof(path_buf)) < 0) {
                ret = EFAULT;
            } else {
                ret = vfs_open(path_buf, arg2);
            }
            break;
        }
        case SYS_FS_READ:
            if (check_user_range(arg2, arg3) < 0) {
                ret = EFAULT;
            } else {
                ret = fs_read(arg1, (void*)arg2, arg3);
            }
            break;
        case SYS_FS_WRITE:
            if (check_user_range(arg2, arg3) < 0) {
                ret = EFAULT;
            } else {
                ret = fs_write(arg1, (const void*)arg2, arg3);
            }
            break;
        case SYS_FS_SEEK:
            ret = fs_seek(arg1, arg2);
            break;
        case SYS_FS_CLOSE:
            ret = fs_close(arg1);
            break;
        case SYS_FS_FSTAT:
            ret = sys_fstat(arg1, (struct fstat_buf*)arg2);
            break;
        case SYS_FS_OPENDIR: {
            char path_buf[PATH_MAX_LEN];
            if (strncpy_from_user(path_buf, (const char*)arg1, sizeof(path_buf)) < 0) {
                ret = EFAULT;
            } else {
                ret = vfs_opendir(path_buf);
            }
            break;
        }
        case SYS_FS_READDIR:
            if (check_user_range(arg2, sizeof(struct dirent)) < 0) {
                ret = EFAULT;
            } else {
                ret = fs_readdir(arg1, (struct dirent*)arg2);
            }
            break;
        case SYS_FS_CLOSEDIR:
            ret = fs_closedir(arg1);
            break;
        case SYS_FS_UNLINK: {
            char path_buf[PATH_MAX_LEN];
            if (strncpy_from_user(path_buf, (const char*)arg1, sizeof(path_buf)) < 0)
                ret = EFAULT;
            else
                ret = vfs_unlink(path_buf);
            break;
        }
        case SYS_FS_MKDIR: {
            char path_buf[PATH_MAX_LEN];
            if (strncpy_from_user(path_buf, (const char*)arg1, sizeof(path_buf)) < 0)
                ret = EFAULT;
            else
                ret = vfs_mkdir(path_buf);
            break;
        }
        case SYS_FS_RMDIR: {
            char path_buf[PATH_MAX_LEN];
            if (strncpy_from_user(path_buf, (const char*)arg1, sizeof(path_buf)) < 0)
                ret = EFAULT;
            else
                ret = vfs_rmdir(path_buf);
            break;
        }
        case SYS_FS_RENAME: {
            char old_buf[PATH_MAX_LEN], new_buf[PATH_MAX_LEN];
            if (strncpy_from_user(old_buf, (const char*)arg1, sizeof(old_buf)) < 0 ||
                strncpy_from_user(new_buf, (const char*)arg2, sizeof(new_buf)) < 0)
                ret = EFAULT;
            else
                ret = vfs_rename(old_buf, new_buf);
            break;
        }
        case SYS_FS_TRUNCATE:
            ret = fs_truncate((fd_t)arg1);
            break;
        case SYS_GETCWD:
            if (check_user_range(arg1, arg2) < 0) {
                ret = EFAULT;
            } else {
                ret = fs_getcwd((char*)arg1, arg2);
            }
            break;
        case SYS_CHDIR: {
            char path_buf[PATH_MAX_LEN];
            if (strncpy_from_user(path_buf, (const char*)arg1, sizeof(path_buf)) < 0) {
                ret = EFAULT;
            } else {
                ret = vfs_chdir(path_buf);
            }
            break;
        }
        case SYS_UNAME:
            ret = sys_uname((struct uname_buf*)arg1);
            break;

        /* ---------- 设备 ---------- */
        case SYS_DEV_OPEN:
            /* arg2 语义由设备类型决定，暂不校验 */
            ret = dev_open(arg1, (void*)arg2);
            break;
        case SYS_DEV_READ:
            if (check_user_range(arg2, arg3) < 0) {
                ret = EFAULT;
            } else {
                ret = dev_read(arg1, (void*)arg2, arg3);
            }
            break;
        case SYS_DEV_WRITE:
            if (check_user_range(arg2, arg3) < 0) {
                ret = EFAULT;
            } else {
                ret = dev_write(arg1, (const void*)arg2, arg3);
            }
            break;
        case SYS_DEV_IOCTL:
            /* arg3 语义由 cmd 决定，暂不校验 */
            ret = dev_ioctl(arg1, arg2, (void*)arg3);
            break;
        case SYS_DEV_CLOSE:
            ret = dev_close(arg1);
            break;
        case SYS_DEV_POLL:
            ret = devtree_poll();
            break;
        case SYS_DEV_EVENT: {
            struct devtree_event ev;
            if (check_user_range(arg1, sizeof(ev)) < 0) {
                ret = EFAULT;
            } else if (devtree_poll_event(&ev) < 0) {
                ret = -1;
            } else if (copy_to_user(arg1, &ev, sizeof(ev)) < 0) {
                ret = EFAULT;
            } else {
                ret = 0;
            }
            break;
        }
        case SYS_BLOCK_INFO: {
            struct block_info info;
            struct blockdev *bd = blockdev_get((uint32_t)arg1);
            if (!bd) {
                ret = ENOENT;
            } else if (check_user_range(arg2, sizeof(info)) < 0) {
                ret = EFAULT;
            } else {
                memset(&info, 0, sizeof(info));
                info.id = bd->id;
                info.sector_size = bd->sector_size;
                info.sector_count = bd->sector_count;
                strncpy(info.name, bd->name, sizeof(info.name) - 1);
                ret = copy_to_user(arg2, &info, sizeof(info)) < 0 ? EFAULT : 0;
            }
            break;
        }
        case SYS_BLOCK_READ:
        case SYS_BLOCK_WRITE: {
            struct task *cur = get_current_task();
            struct blockdev *bd = blockdev_get((uint32_t)arg1);
            if (!cur || cur->euid != 0) {
                ret = EPERM;
            } else if (!bd) {
                ret = ENOENT;
            } else if (arg3 == 0 || arg3 > 256 ||
                       check_user_range(arg4, arg3 * bd->sector_size) < 0) {
                ret = EFAULT;
            } else if (arg1 == 0) {
                ret = EINVAL;
            } else if (syscall_no == SYS_BLOCK_READ) {
                ret = blockdev_read(bd, arg2, arg3, (uint8_t*)arg4);
            } else {
                ret = blockdev_write(bd, arg2, arg3,
                                     (const uint8_t*)arg4);
            }
            break;
        }


       

        

        /* ---------- 系统控制 ---------- */
        case SYS_RTC_GET_TIME: {
            if (check_user_range(arg1, sizeof(struct rtc_time)) < 0) {
                ret = EFAULT;
            } else {
                struct rtc_time t;
                int r = rtc_read(&t);
                if (r < 0) {
                    ret = r;
                } else if (copy_to_user(arg1, &t, sizeof(t)) < 0) {
                    ret = EFAULT;
                } else {
                    ret = OK;
                }
            }
            break;
        }
        case SYS_GETRANDOM: {
            /* 由内核 CSPRNG 填充用户缓冲区，用于 salt / 密钥等安全场景。 */
            uint32_t n = arg2;
            if (n == 0) { ret = 0; break; }
            if (n > 4096) n = 4096;
            if (check_user_range(arg1, n) < 0) {
                ret = EFAULT;
            } else {
                random_bytes((void*)arg1, n);
                ret = (int)n;
            }
            break;
        }

        /* ---------- VFS 权限 ---------- */
        case SYS_CHMOD: {
            char path_buf[PATH_MAX_LEN];
            if (strncpy_from_user(path_buf, (const char*)arg1, sizeof(path_buf)) < 0)
                ret = EFAULT;
            else
                ret = vfs_chmod(path_buf, (uint16_t)arg2);
            break;
        }
        case SYS_CHOWN: {
            char path_buf[PATH_MAX_LEN];
            if (strncpy_from_user(path_buf, (const char*)arg1, sizeof(path_buf)) < 0)
                ret = EFAULT;
            else
                ret = vfs_chown(path_buf, (int)arg2, (int)arg3);
            break;
        }
        case SYS_CHGRP: {
            char path_buf[PATH_MAX_LEN];
            if (strncpy_from_user(path_buf, (const char*)arg1, sizeof(path_buf)) < 0)
                ret = EFAULT;
            else
                ret = vfs_chgrp(path_buf, (int)arg2);
            break;
        }
        case SYS_VFS_STAT: {
            char path_buf[PATH_MAX_LEN];
            struct vfs_stat st;
            if (strncpy_from_user(path_buf, (const char*)arg1, sizeof(path_buf)) < 0 ||
                check_user_range(arg2, sizeof(st)) < 0) {
                ret = EFAULT;
            } else {
                int r = vfs_stat_path(path_buf, &st);
                if (r != OK) {
                    ret = r;
                } else if (copy_to_user(arg2, &st, sizeof(st)) < 0) {
                    ret = EFAULT;
                } else {
                    ret = OK;
                }
            }
            break;
        }
        case SYS_GETCRED: {
            struct task *cur = get_current_task();
            struct task_cred_info info;
            if (!cur) { ret = EINVAL; break; }
            if (check_user_range(arg1, sizeof(info)) < 0) { ret = EFAULT; break; }
            memset(&info, 0, sizeof(info));
            info.uid = cur->uid;
            info.euid = cur->euid;
            info.gid = cur->gid;
            info.egid = cur->egid;
            info.ngroups = cur->ngroups;
            for (int i = 0; i < TASK_GROUPS_MAX && i < cur->ngroups; i++)
                info.groups[i] = cur->groups[i];
            if (copy_to_user(arg1, &info, sizeof(info)) < 0) ret = EFAULT;
            else ret = OK;
            break;
        }
        case SYS_REBOOT:
            if (arg1 == ACPI_CMD_HALT) {
                ret = acpi_poweroff();
            } else if (arg1 == ACPI_CMD_REBOOT) {
                ret = acpi_reboot();
            } else {
                ret = EINVAL;
            }
            /* 成功的话系统已经关了/重启了；到这里说明失败 */
            break;
        
        
            /* ---------- 网络 ---------- */
        case SYS_SOCKET:
            ret = sys_socket((int)arg1, (int)arg2, (int)arg3);
            break;
        case SYS_BIND:
            ret = sys_bind((int)arg1, (const void*)arg2, arg3);
            break;
        case SYS_SENDTO:
            ret = sys_sendto((int)arg1, (const void*)arg2, arg3,
                             (const void*)arg4, arg5);
            break;
        case SYS_RECVFROM:
            ret = sys_recvfrom((int)arg1, (void*)arg2, arg3,
                               (void*)arg4, (uint32_t*)arg5);
            break;
        case SYS_SOCKCLOSE:
            ret = sys_sockclose((int)arg1);
            break;
        case SYS_CONNECT:
            ret = sys_connect((int)arg1, (const void*)arg2, arg3);
            break;
        case SYS_LISTEN:
            ret = sys_listen((int)arg1, (int)arg2);
            break;
        case SYS_ACCEPT:
            ret = sys_accept((int)arg1, (void*)arg2, (uint32_t*)arg3);
            break;


        /* ---------- 图形 ---------- */

        case SYS_INPUT_POLL:
            ret = sys_input_poll((struct input_event*)arg1);
            break;
        case SYS_INPUT_CLAIM:
            ret = sys_input_claim();
            break;
        case SYS_FB_MAP:
            ret = sys_fb_map((struct fb_user_info*)arg1);
            break;
        case SYS_FB_CLAIM:
            ret = sys_fb_claim();
            break;
        case SYS_FB_CURSOR_HIDE:
            ret = sys_fb_cursor_hide();
            break;
        case SYS_FB_CURSOR_SYNC:
            ret = sys_fb_cursor_sync();
            break;
        case SYS_FB_FLUSH:
            ret = sys_fb_flush(arg1, arg2, arg3);
            break;
        case SYS_FB_FLUSH_RECTS:
            ret = sys_fb_flush_rects(arg1, (int)arg2);
            break;



        
        case SYS_PTY_OPEN:
            ret = sys_pty_open((int*)arg1);
            break;
        case SYS_PTY_READ:
            ret = sys_pty_read((int)arg1, (void*)arg2, arg3);
            break;
        case SYS_PTY_WRITE:
            ret = sys_pty_write((int)arg1, (const void*)arg2, arg3);
            break;
        case SYS_PTY_CLOSE:
            ret = sys_pty_close((int)arg1);
            break;
        case SYS_PTY_SET_FG:
            ret = sys_pty_set_fg((int)arg1, (uint32_t)arg2);
            break;
        case SYS_PTY_AVAIL:
            ret = sys_pty_avail((int)arg1);
            break;
        case SYS_FD_AVAIL:
            ret = sys_fd_avail((int)arg1);
            break;
        case SYS_PTY_SET_WINSIZE:
            ret = sys_pty_set_winsize((int)arg1, (uint16_t)arg2, (uint16_t)arg3);
            break;
        case SYS_TERM_SET_RAW:
            ret = sys_term_set_raw((int)arg1);
            break;
        case SYS_TERM_GET_WINSIZE:
            ret = sys_term_get_winsize((uint32_t*)arg1);
            break;


        

        case SYS_NET_SET_IF:
            ret = sys_net_set_if(arg1, arg2, arg3);
            break;
        case SYS_NET_GET_IF:
            ret = sys_net_get_if((struct net_if_info*)arg1);
            break;
        case SYS_NET_SET_DNS:
            ret = sys_net_set_dns(arg1);
            break;
        case SYS_NET_GET_DNS:
            ret = (int)net_get_dns();
            break;









        default:
            kprintf("[SYSCALL] Unknown syscall %d\n", syscall_no);
            ret = ENOSYS;
    }

    // kprintf("[SYSCALL] regs=%p regs->eax=%d ret=%d\n",
    //         regs, regs->eax, ret);


    regs->eax = ret;

    /* 返回用户态前投递 pending signals。
     * 可能改 regs->eip / user_esp（投递 handler）
     * 或杀进程 + schedule（不返回）。 */
    struct task *cur = get_current_task();
    if (cur) {
        signal_deliver_pending(regs, cur);
    }
}