#ifndef TASK_H
#define TASK_H

#include <stdint.h>
#include <volume.h>
#include <path.h>
#include <fs.h>
#include <device.h>
#include <proc.h>
#include <signal.h>
#include <ipc.h>
#include <net_sock.h>
#include <pty.h>
#include <token.h>

/* ---------- I/O slot（进程的标准流端点） ---------- */

#define IO_SLOT_DEFAULT   0   /* 用内核默认（tty） */
#define IO_SLOT_FILE      1   /* 绑到一个 fs_handle */
#define IO_SLOT_NULL      2   /* 丢弃 */
#define IO_SLOT_PIPE_READ   3
#define IO_SLOT_PIPE_WRITE  4
#define IO_SLOT_PTY_MASTER  5
#define IO_SLOT_PTY_SLAVE   6

struct io_slot {
    uint8_t  type;
    uint8_t  reserved[3];
    int      fd;              /* IO_SLOT_FILE 时有效；其他为 -1 */
};

/* ---------- 进程 spawn 时的重定向参数 ---------- */
#define SPAWN_FD_INHERIT   (-1)
#define SPAWN_FD_NULL      (-2)
#define SPAWN_FD_TTY       (-3)
/* redir_*_pipe 专用：复制父进程 stdout slot 上的 IPC pipe 句柄。
 * 登录成功信号等敏感对象只能通过句柄继承传递，不能有可猜测的名字。 */
#define SPAWN_PIPE_FROM_STDOUT (-2)

/* 进程状态 */
#define TASK_STATE_READY         0   /* 就绪 */
#define TASK_STATE_RUNNING       1   /* 运行中 */
#define TASK_STATE_WAITING_CHILD 2   /* 等子进程退出（waitpid） */
#define TASK_STATE_SLEEPING      3   /* 睡眠中（sleep） */
#define TASK_STATE_ZOMBIE        4   /* 已退出，等父进程回收 */
#define TASK_STATE_WAITING_PIPE  5
#define TASK_STATE_WAITING_PTY   6
#define TASK_STATE_WAITING_IO    7
#define TASK_STATE_WAITING_WORK  8

/* task flags（追加字段，不影响 switch_to 固定偏移） */
#define TASK_FLAG_KTHREAD        0x01u

#define TIME_SLICE_TICKS 10

/* 内核栈大小。
 * syscall 路径会嵌套 fs -> fat32 -> 目录/LFN 解析，4KB 栈在 rename
 * 这类深调用下会越界并破坏相邻物理页。统一使用 16KB 内核栈。
 * start.asm 中的 KERNEL_STACK_SIZE 必须与此保持一致。 */
#define KERNEL_STACK_PAGES 4
#define KERNEL_STACK_SIZE  (KERNEL_STACK_PAGES * 4096u)

/* 传参 */
#define ARGV_MAX  16
#define ARG_MAX   256

#define ENVP_MAX  16
#define ENV_MAX   256



/* 进程分级 */
#define CLASS_USER     0   /* 普通用户程序 */
#define CLASS_SERVICE  1   /* 服务进程 */
#define CLASS_KERNEL   2   /* 内核创建（IDLE / WM） */

/* 能力位 */
#define CAP_NONE         0x00
#define CAP_KILL_OTHER   0x01   /* 杀非子进程（当前无使用者，预留） */
#define CAP_DISPLAY      0x02   /* fb_claim / input_claim */
#define CAP_MMIO         0x04   /* SYS_FB_MAP */
#define CAP_SPAWN_SYS    0x08   /* spawn 时给子进程 SERVICE class 或非 0 caps */
#define CAP_RAW_DEV      0x10   /* SYS_DEV_OPEN（当前不检查，预留） */
#define CAP_AUTH_SERVICE 0x20   /* 认证服务：签发登录令牌、独占账户库 */

/* CAP_AUTH_SERVICE 故意不包含在 CAP_ALL 中：只有 init 在启动 AUTH
 * 服务时显式授予，普通服务/用户进程即使拿到 CAP_SPAWN_SYS 也须
 * 明确写出该位才能传递，避免“能力全家桶”意外扩散。 */
#define CAP_ALL  (CAP_KILL_OTHER | CAP_DISPLAY | CAP_MMIO | \
                  CAP_SPAWN_SYS | CAP_RAW_DEV)

/* ---------- 进程凭证 ---------- */
#define TASK_GROUPS_MAX 8

/* spawn 时传给 task_create 的初始凭证；NULL 表示 root（UID/GID 0）。 */
struct task_cred {
    uint16_t uid;
    uint16_t gid;
    uint16_t euid;
    uint16_t egid;
    uint16_t groups[TASK_GROUPS_MAX];
    uint8_t  ngroups;
};



/* 就绪队列（在 task.c 中定义） */
extern struct task *ready_queue_head;
extern struct task *ready_queue_tail;

/* 阻塞链表：WAITING_CHILD / SLEEPING / ZOMBIE 都挂在这里 */
extern struct task *blocked_list_head;
extern struct task *blocked_list_tail;

extern struct task *current_task;


struct vma;
/* 字段偏移约定（与 start.asm 的 switch_to 强耦合）：
 *   offset 0  = pid
 *   offset 4  = state
 *   offset 8  = time_slice
 *   offset 12 = pgd
 *   offset 16 = kernel_stack_phys
 *   offset 20 = kernel_esp
 * 修改前 6 个字段的顺序，必须同步修改 start.asm 的 switch_to。
 */
struct task {
    uint32_t pid;
    uint32_t state;
    uint32_t time_slice;
    uint32_t *pgd;
    uint32_t kernel_stack_phys;
        /* kernel_esp: 最近一次切走时的栈位置。
     * 语义：
     *   - 首次调度前，由 task_create 构造为"callee-saved 起始位置"
     *   - 每次 switch_to 保存 prev 时，写入 schedule 栈帧的位置
     *   - 被恢复时，switch_to 从这里加载 esp，pop callee-saved 后 ret
     * 不再由入口 stub 维护。
     */
    uint32_t kernel_esp;
    uint32_t user_stack_virt;
    uint32_t entry_point;
    struct task *next;
    uint32_t creator_pid;            /* 创建者的 pid，仅记录用 */
    int exit_status;

    /* 进程分级 + 能力（不占前 6 字段偏移） */
    uint8_t  class;
    uint8_t  in_schedule;
    uint8_t  reserved_priv[2];
    uint32_t caps;

    /* 进程凭证（Unix 风格）：真实/有效 UID、GID 与附加组 */
    uint16_t uid;
    uint16_t gid;
    uint16_t euid;
    uint16_t egid;
    uint16_t groups[TASK_GROUPS_MAX];
    uint8_t  ngroups;
    uint8_t  cred_reserved[3];

    uint32_t heap_base;
    uint32_t heap_brk;
    uint32_t heap_limit;

    uint32_t sleep_ticks;
    uint64_t cpu_ticks;
    struct task *wait_target;
    uint64_t wait_deadline;          /* WAITING_CHILD 的超时时刻（tick） */

    char image[32];                  /* 程序基名，如 "WM"/"SHELL" */
    char cwd_volume[VOL_NAME_LEN];
    char cwd_path[PATH_MAX_LEN];

    struct fs_handle  fs_handles[FS_MAX_HANDLES];
    struct dev_handle dev_handles[DEV_MAX_HANDLES];

    /* ---------- 进程对象模型 ---------- */
    uint32_t refcount;               /* self 引用 + 每个 proc_handles[i] */
    uint8_t  zombie;                 /* 1 = 已退出，等回收 */
    struct task *proc_next;          /* 全局进程链表 next */
    struct task *grave_next;         /* graveyard 链表 next */
    struct proc_handle proc_handles[PROC_MAX_HANDLES];

    struct io_slot stdin_slot;
    struct io_slot stdout_slot;
    struct io_slot stderr_slot;

    /* ---------- 信号 ---------- */
    uint32_t pending_signals;            /* 位图：bit N = 信号 N pending */
    uint32_t blocked_signals;            /* 信号掩码 */
    struct sig_action sig_actions[32];   /* 每信号的 handler */

    /* ---------- 状态字段扩展 ---------- */
    struct pipe *wait_pipe;   /* WAITING_PIPE 时有效 */

    /* ---------- 虚拟地址区间 ---------- */
    struct vma *vma_list;   /* 按 start 升序；NULL = 空 */

    /* ---------- IPC ---------- */
    struct ipc_handle ipc_handles[IPC_MAX_HANDLES];
    struct pty_handle pty_handles[PTY_MAX_HANDLES];

    /* ---------- 登录令牌句柄（内核对象，不可伪造） ---------- */
    struct token_handle token_handles[TOKEN_HANDLES_MAX];

    struct sock_handle sock_handles[SOCK_MAX_HANDLES];

    /* 登录会话：由 init 在登录成功时创建，子进程默认继承。 */
    uint32_t session_id;

    /* ---------- 多线程 ----------
     * 同一进程的线程共享 tgid（线程组 id，等于组长 pid）。
     * 普通进程 tgid == pid；线程 tgid 指向组长，tid 为自己的 pid。
     * 新字段由 task_create/task_create_thread 显式初始化；PCB 创建时
     * 整体 memset 0，字段追加在结构体尾部，不改变前 6 个固定偏移。 */
    uint32_t tgid;
    uint32_t tid;
    uint8_t  is_thread;
    uint8_t  thread_reserved[3];

    /* ---------- kernel thread / wait queue 扩展 ----------
     * 仍追加在结构体尾部，不改变 switch_to 使用的固定偏移。 */
    uint32_t flags;
    void (*kthread_fn)(void *);
    void *kthread_arg;
    void *wait_chan;
};

void enqueue_task(struct task **head, struct task **tail, struct task *task);
struct task *dequeue_task(struct task **head, struct task **tail);
void remove_task_from_queue(struct task **head, struct task **tail, struct task *task);

/* 阻塞/唤醒 */
void block_current(uint32_t new_state);
void unblock_task(struct task *t, uint32_t new_state);
void wake_up_waiters(struct task *target);

struct task *task_create(uint32_t entry_point, uint32_t *pgd,
                         int argc, char *const argv[],
                         int envc, char *const envp[],
                         int redir_in_fd, int redir_out_fd, int redir_err_fd,
                         int redir_in_pipe, int redir_out_pipe, int redir_err_pipe,
                         int redir_in_pty, int redir_out_pty, int redir_err_pty,
                         uint8_t child_class, uint32_t child_caps,
                         const struct task_cred *cred,
                         uint32_t session_id, struct login_token *token);
/* 在当前进程的线程组内创建一个线程：共享页目录/凭证/会话，
 * entry 为用户态函数地址，user_stack 为栈顶，arg 为唯一参数。
 * 返回新线程；失败返回 NULL。 */
struct task *task_create_thread(uint32_t entry, uint32_t user_stack,
                                uint32_t arg);
struct task *get_current_task(void);
void set_current_task(struct task *task);
uint32_t task_alloc_pid(void);
void scheduler_start(void) __attribute__((noreturn));
void task_exit(struct task *task, int status);

/* 强制终止进程（不释放 self 引用——由调用者决定）。
 * 语义：
 *   - 标记 zombie
 *   - 从所有队列移除，挂到 blocked_list
 *   - 唤醒等待者
 *   - 如果它是键盘前台，恢复父进程为前台
 * 被 kill 或用户异常时使用。 */
void task_terminate(struct task *t, int status);

#endif