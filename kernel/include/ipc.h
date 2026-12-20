#ifndef IPC_H
#define IPC_H

#include <stdint.h>

/* ---------- 常量 ---------- */
#define IPC_MAX_PIPES     64
/* init 需要同时持有认证通道、登录成功管道以及每个会话的控制管道。 */
#define IPC_MAX_HANDLES   16
#define PIPE_BUF_SIZE     4096

/* ---------- handle 类型 ---------- */
#define IPC_PIPE_READ     1
#define IPC_PIPE_WRITE    2

/* ---------- 命名 pipe ---------- */
#define PIPE_NAME_MAX  32
#define IPC_MAX_NAMED  32

/* ---------- pipe ---------- */
struct pipe {
    uint8_t  buf[PIPE_BUF_SIZE];
    uint32_t read_pos;
    uint32_t write_pos;
    uint32_t count;
    uint32_t refcount;
    uint8_t  readers;
    uint8_t  writers;
    uint8_t  used;
    uint8_t  reserved;
};

/* ---------- 每进程句柄 ---------- */
struct ipc_handle {
    uint8_t       used;
    uint8_t       type;
    uint16_t      reserved;
    struct pipe  *pipe;
};

/* 前向声明 */
struct task;

/* ---------- 生命周期 ---------- */
void  ipc_init(void);
void  ipc_release_all(struct task *t);
/* 进程退出时摘掉它创建的命名 pipe（名字表与 pipe 池容量有限，
 * 应用不 unlink 会把后续窗口的 event pipe 全卡死）。 */
void  ipc_unlink_owned(uint32_t owner_pid);

/* ---------- pipe 对象 ---------- */
struct pipe *pipe_alloc(void);
void         pipe_free(struct pipe *p);

/* ---------- 句柄分配 ---------- */
int   ipc_handle_alloc(struct task *t, struct pipe *p, int type);
int   ipc_handle_alloc_at(struct task *t, struct pipe *p, int type, int slot);
void  ipc_handle_close(struct task *t, int h);

/* ---------- 读写 ---------- */
int   pipe_read(struct pipe *p, uint8_t *buf, uint32_t n);
int   pipe_write(struct pipe *p, const uint8_t *buf, uint32_t n);

/* ---------- spawn 用：复制父进程的 handle 到子进程 ---------- */
int   ipc_dup_handle(struct task *parent, int parent_h, struct task *child,
                     int *out_child_h, int *out_child_type);
int   ipc_dup_handle_at(struct task *parent, int parent_h, struct task *child,
                        int child_slot);

/* ---------- 唤醒 ---------- */
void  pipe_wakeup_all(struct pipe *p);

/* ---------- 系统调用 ---------- */
int   sys_pipe(int *fds_user);
int   sys_pipe_read(int h, void *buf_user, uint32_t n);
int   sys_pipe_write(int h, const void *buf_user, uint32_t n);
int   sys_ipc_close(int h);


/* 创建命名 pipe。返回本进程的读、写 handle（写入 fds_user[0..1]）。
 * 名字已存在返回 EEXIST。 */
int sys_pipe_named(const char *name_user, int *fds_user);

/* 打开已存在的命名 pipe。wr=1 打开写端，wr=0 打开读端。
 * 返回本进程 handle；名字不存在返回 ENOENT。 */
int sys_pipe_open(const char *name_user, int wr);

/* 删除名字。已打开的句柄不受影响，最后一个句柄关闭时对象销毁。 */
int sys_pipe_unlink(const char *name_user);

/* 查询 pipe 可读字节数。 */
int sys_pipe_avail(int h);

#endif