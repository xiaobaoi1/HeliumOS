# 异步 I/O 与内核线程设计

## 目标

当前 `fs_write -> FAT32 -> ATA/AHCI` 是同步路径：

- `fat32_write_file()` 逐扇区调用 `ata_write_sector()`；
- AHCI `ahci_issue()` 轮询 `PORT_CI`，没有 IRQ 完成路径；
- 每次 `fs_write()` 末尾调用 `ata_flush()`；
- 没有通用数据缓存、写回线程和 `fsync`；
- `blockdev` 只有同步回调。

目标是：

```text
用户 write()
  -> 写入内核 buffer cache
  -> 标记 dirty
  -> 立即返回

后台 kflusher
  -> 批量写回 dirty buffers
  -> 通过异步 blockdev request 提交
  -> 完成后 clear dirty

用户 read()
  -> cache hit 直接返回
  -> cache miss 提交读请求并阻塞等待
```

## 内核线程设计决定

### 不伪造 Windows 式 System 进程

Windows 的 `System` 进程是承载 kernel thread 的进程对象；Linux 使用
`kthreadd` + 独立内核任务（`mm = NULL`）。

HeliumOS 当前 `struct task` 已经同时承载进程/线程信息，所以采用 Linux 式轻量模型：

```text
kernel thread = 特殊 task
  pgd = page_directory
  无用户地址空间、无 VMA、无用户栈
  class = CLASS_KERNEL
  tgid = pid
  is_thread = 0
  flags = TASK_FLAG_KTHREAD
```

不需要用户态 “System” 进程，也不需要 Task Manager 的 System 分组。

### 第一阶段直接 kthread_create

第一阶段由内核直接创建固定内核线程：

```text
kworker    执行 workqueue / 块请求 / PIO 回退
kflusher   后续负责 dirty buffer 写回
```

**暂不实现 `kthreadd`。** 等出现动态创建/销毁内核线程、per-CPU worker 等需求时，
再增加内核态 `kthreadd` 作为内核线程父任务；它不是用户态 System 进程。

### kernel thread 生命周期

- `kthread_create()` 分配 PCB 和内核栈，构造 `switch_to` 可恢复的 trampoline 栈帧；
- `kthread_entry()` 调用 `kthread_fn(kthread_arg)`；
- `kthread_exit()` 标记 zombie、释放内核栈/PCB，不释放内核页目录；
- `proc_free_pcb()` 对 `TASK_FLAG_KTHREAD` 跳过 `vmm`/VMA 清理。

## 同步原语

已实现最小基础：

```text
wait_queue_sleep(chan, state)
wait_queue_wake(chan)
irq_save_flags() / irq_restore_flags()
workqueue_submit()
kworker
```

单 CPU 临界区通过关中断保护；后续引入异步块请求时再扩展为完整 spinlock/irqsave 语义。

## 关机 flush

重启/关机路径必须先把挂起写入刷盘：

```text
sys_reboot(SYS_REBOOT)
  -> fs_sync_all()
       -> 后续：flush dirty buffer cache
       -> blockdev_flush_all()
            -> AHCI FLUSH CACHE EXT
            -> ATA FLUSH CACHE
  -> acpi_poweroff() / acpi_reboot()
```

当前已接入 `fs_sync_all()` 和 `blockdev_flush_all()`；AHCI 增加
`ATA_CMD_FLUSH_CACHE_EXT` 路径。后续 buffer cache 接入后，`fs_sync_all()` 会先等待
dirty buffer 写回，再刷新块设备。

## 当前实现状态

已实现：

```text
kthread_create / kthread_trampoline / kthread_exit
wait_queue / workqueue / kworker / kflusher
TASK_FLAG_KTHREAD（不暴露给用户任务列表和 kill 路径）
block_request（submit / wait）与 kworker 执行
sector bcache（read / write / dirty / flush）
FAT32 通过 blockdev + bcache 读写
连续整扇区写合并
SYS_FS_SYNC（用户态 fs_sync）
SYS_FS_FSYNC（per-fd fsync）
SYS_REBOOT -> fs_sync_all -> bcache_flush_all -> blockdev_flush_all
AHCI FLUSH CACHE EXT
共享 IRQ 链（AHCI + rtl8139/e1000 共用 PCI IRQ）
AHCI 中断完成：kworker/用户等待 PORT_IS.DHRS，IRQ 唤醒；启动早期回退轮询
bcache 连续 dirty 扇区合并写回（最多 16 扇区 bounce）
bcache 满且全 dirty 时先回写再重试分配
```

当前写入语义：

```text
write() -> 写入 bcache dirty 扇区并返回
kflusher 每秒写回 dirty 扇区
fs_sync()/fs_sync_all() 等待 bcache + 块设备 flush
SYS_REBOOT 前执行 fs_sync_all()
```

注意：AHCI 目前是“提交 DMA 命令后阻塞 kworker 等待 IRQ 完成”，不是
多请求队列并行；尚未实现完整掉电事务日志。ATA PIO/BMIDE 仍走 kworker
串行同步回退。

## 用户态权限与可写目录

VFS 权限模型下普通用户只能写自己的 `SYS:/USERS/<name>` 与 `SYS:/TMP`：

- `init` 为会话提供 `USER` / `HOME` / `USERPROFILE` / `DESKTOP` / `TMPDIR`；
- `term` 启动 shell 时传递上述环境，shell 启动后 `chdir(HOME)`；
- `/TMP` 默认权限 0777；
- `open(..., O_CREAT, mode)` 保留执行位，TCC 生成的 ELF 为 0777；
- `kilo` 保存文件时显式传 0644。

## 后续阶段

1. ATA PIO/BMIDE 真异步 worker；AHCI 多命令队列并行；
2. bcache 读预取、按设备/超时更精细的写回限流；
3. `fsync(fd)` / close 语义细化（当前 fsync 刷新整个设备）；
4. 热拔出和掉电场景的完整一致性测试；
