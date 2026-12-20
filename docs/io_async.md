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

## 后续阶段

1. FAT32 改走 blockdev，增加批量连续扇区写；
2. `block_request` 异步请求队列和 completion；
3. buffer cache / lazy write / kflusher；
4. AHCI IRQ DMA、共享 IRQ；ATA PIO/BMIDE worker；
5. 增加 `fsync` / `sync` 系统调用，明确 write/close/fsync 语义；
6. 热拔出前 flush/discard dirty cache。
