# 设备与卷模型

本文记录 HeliumOS 当前的设备层，以及后续动态驱动/热插拔的实现边界。

## 当前阶段

已经完成：

```text
blockdev 抽象
devtree 设备节点
blockdev ↔ devtree 关联
ATA/AHCI 注册 blockdev
AHCI 端口重扫
设备 ADD/REMOVE 事件队列
IDLE -> SYS_DEV_POLL 低频兜底轮询
DEVMGR 用户态服务
DEVMGR -> SYS_DEV_POLL / SYS_DEV_EVENT
SYSTEM/DRIVERS 驱动清单扫描
```

已经支持最小用户态驱动加载：

```text
DEVMGR 扫描 SYSTEM/DRIVERS/*.INI
按 class/bus 匹配 EVENT_ADD
启动 manifest 指定的 ELF
传递 device id / blockdev id / bus / name
```

已支持：

```text
新 blockdev 的 MBR/GPT 分区探测
新 FAT32 分区自动注册为 A:/B:...
已有卷通过底层设备指针去重
SYS 卷不会被当作可移动卷卸载
可移动卷卸载时使所有进程的打开句柄失效
FAT32 挂载槽在卸载后复用
```

尚未完成：

```text
真实硬件 MMIO/IRQ/DMA 资源授权
驱动隔离与撤销
USB 总线
PCIe hotplug
内核模块加载器
```

## blockdev

`kernel/include/blockdev.h` 提供：

```c
struct blockdev {
    uint32_t id;
    uint32_t sector_size;
    uint64_t sector_count;
    void *priv;
    int (*read)(void*, uint32_t, uint32_t, uint8_t*);
    int (*write)(void*, uint32_t, uint32_t, const uint8_t*);
    void (*flush)(void*);
    char name[24];
};
```

ATA/AHCI 当前注册：

```text
ata0 -> blockdev id=1
```

`fat32` 仍保留原有 ATA 读写路径；后续会改为只依赖 `blockdev`。

## devtree

`kernel/include/devtree.h` 定义设备节点、总线和事件：

```text
DEVTREE_BUS_PLATFORM
DEVTREE_BUS_PCI
DEVTREE_BUS_AHCI
DEVTREE_BUS_USB

DEVTREE_EVENT_ADD
DEVTREE_EVENT_REMOVE
DEVTREE_EVENT_CHANGE
```

当前每个 blockdev 对应一个 `DEVTREE_CLASS_BLOCK` 节点。

## 热插拔轮询

不在 PIT IRQ 中做 AHCI 扫描。`DEVMGR` 服务每 500ms 主动触发，`IDLE`
每 1s 做兜底：

```text
SYS_DEV_POLL -> devtree_poll
  -> ahci_rescan()
  -> ata_rescan()    (仅端口发生变化)
```

`DEVMGR` 通过：

```text
SYS_DEV_EVENT
```

读取事件，并记录：

```text
devmgr: ADD id=1 class=1 bus=AHCI name=ata0
```

驱动清单目录：

```text
SYS:/SYSTEM/DRIVERS
```

示例 manifest：

```ini
name=drvprobe
path=DRVPROBE.ELF
class=1
bus=2
```

- `class=1` 表示 block；
- `bus=2` 表示 AHCI；
- `path` 必须是系统驱动目录内的 ELF。

DEVMGR 启动驱动时传递：

```text
--id <devtree id>
--class <class>
--bus <bus>
--block <blockdev id>
--name <device name>
```

## 用户态 block ABI

新增 syscall：

```text
SYS_BLOCK_INFO  178
SYS_BLOCK_READ  179   root only
SYS_BLOCK_WRITE 180   root only
```

用户态接口：

```c
struct block_info {
    uint32_t id;
    uint32_t sector_size;
    uint64_t sector_count;
    char name[24];
};

block_info(id, &info);
block_read(id, lba, count, buf);
block_write(id, lba, count, buf);
```

示例驱动 `user/drvprobe.c` 读取 `ata0` 的 block info 和第一个扇区，
QEMU 验证日志：

```text
devmgr: manifest 'drvprobe' ...
devmgr: ADD ... bd=1 name=ata0
devmgr: launch drvprobe ... handle=0
drvprobe: block_info=0
drvprobe: block_read=0 magic=eb63
drvprobe: done
```

AHCI `rescan` 会：

- 发现 present + SIG_ATA 的新端口，分配 CLB/FIS/CT/DMA 并启动端口；
- 发现已移除端口，停止端口并释放资源；
- 更新 `devtree` 事件队列。

当前行为：

- 新 blockdev 会被 VOLMGR 扫描分区并自动挂载 FAT32 卷；
- 已有卷用底层设备指针去重，避免 `ata_rescan` 重建 blockdev id 后重复挂载；
- SYS 卷不会被当作可移动卷卸载；如果 SYS 所在块设备被移除，ATA rescan 会拒绝销毁该块设备并记录错误；
- 可移动卷卸载时，`volume_unregister()` 先遍历所有任务，把指向该卷的
  `fs_handles` 置为失效，再调用 `fat32_unmount()` 释放挂载槽；
- 卸载后再次插入同类型介质可以复用 FAT32 挂载槽，不会因为历史挂载次数耗尽槽位。

## 后续接口

下一阶段应增加：

```text
device_open(id)
device_ioctl(id, cmd, arg)
device_event_poll()
```

以及用户态 `DEVMGR`：

```text
SYS:/SYSTEM/DRIVERS/...
SYS:/SYSTEM/CONFIG/DRIVER.DB
```

驱动加载只允许从 `SYSTEM/DRIVERS`，不自动执行可移动介质上的驱动。

## SYS 的关系

SYS 识别不依赖动态驱动：

```text
built-in AHCI/ATA
  -> blockdev
  -> PARTITION/GPT probe
  -> FAT32 probe
  -> volume identity + SYSTEM/VERSION
  -> SYS
```

因此即使 DEVMGR 尚未启动，启动盘也能被识别。
