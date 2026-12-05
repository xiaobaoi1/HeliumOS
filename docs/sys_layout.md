# SYS:/ 文件系统布局

本文描述 HeliumOS 系统卷 `SYS:/` 的顶层目录约定。

设计目标是：

- 系统核心、用户应用、用户数据、共享资源分开；
- 只借鉴 Windows 的“系统目录 / 程序目录 / 用户目录”分层思想，
  不照搬 `System32`、`Program Files` 等命名；
- 顶层目录固定为 8.3 风格的大写名称，减少 FAT32 与路径解析差异；
- 系统服务只依赖 `SYSTEM/`，普通应用可以依赖 `SYSTEM/LIB` 和 `SHARE/`；
- 用户可写数据只放在 `USERS/` 和 `TMP/`。

## 目录树

```text
SYS:/
├── BOOT/                   引导加载器与内核
│   └── grub/
├── SYSTEM/                 只读系统区
│   ├── VERSION              SYS 根标记（HELIUMOS）
│   ├── BIN/                系统进程与核心程序
│   ├── LIB/                运行时共享库
│   ├── FONTS/              系统字体
│   ├── CONFIG/             系统配置、账户、权限、输入法词库
│   ├── TOOLS/              命令行工具
│   ├── TESTS/              系统自带测试程序
│   ├── DRIVERS/            用户态驱动与 manifest
│   └── DEV/                开发环境
│       ├── TCC
│       ├── INCLUDE/
│       └── LIB/
├── APPS/                   面向用户的应用程序
├── SHARE/                  只读共享资源
│   ├── ICONS/              文件/应用图标
│   └── EXAMPLES/           示例媒体
├── USERS/                  用户主目录
│   └── <username>/
│       ├── desktop/
│       ├── documents/
│       ├── downloads/
│       ├── photos/
│       └── music/
└── TMP/                    临时文件
```

## 顶层目录职责

| 目录 | 内容 | 可写 |
|---|---|---|
| `BOOT/` | GRUB、`kernel.elf` | 否 |
| `SYSTEM/` | 操作系统自身 | 否（安装/升级除外） |
| `APPS/` | 用户可见程序 | 否 |
| `SHARE/` | 壁纸、示例、图标等共享资源 | 否 |
| `USERS/` | 每个用户的主目录 | 用户自己的目录可写 |
| `TMP/` | 临时文件 | 是 |

`SYSTEM/` 不再放用户应用；`USERS/` 不再放系统程序。

## SYSTEM/BIN

系统进程和核心程序：

```text
INIT
IDLE
SHELL
WM
DESKTOP
TERM
LOGON
AUTHD
DHCPCLIENT
TASKMGR
```

这些程序由内核或 `INIT` 以绝对路径启动，必须始终存在。

## SYSTEM/TOOLS

命令行工具，由 SHELL 通过 `PATH` 查找：

```text
CAT ECHO HEAD TAIL WC GREP FIND HEXDUMP COUNT
```

## SYSTEM/TESTS

系统测试程序，例如：

```text
TEST
TESTKILL
TEST_WRITE
TEST_DL
TEST_PERM
...
```

测试的临时文件应放在 `TMP/`。

## SYSTEM/DEV

开发环境：

```text
SYSTEM/DEV/TCC
SYSTEM/DEV/INCLUDE/
SYSTEM/DEV/LIB/
```

TCC 的头文件和库路径使用：

```text
SYS:/SYSTEM/DEV/INCLUDE
SYS:/SYSTEM/DEV/LIB
```

## APPS

用户应用，例如：

```text
ABOUT
CALC
PHOTOS
NETSURF
7ZGUI
MEDIA
KILO
METHYLATE
```

应用可以读取 `SHARE/`，但不应该把可写数据写到 `APPS/`。

## SHARE

共享只读资源：

```text
SHARE/BACKGROUND.BMP
SHARE/ICONS/FOLDER.BMP
SHARE/ICONS/EXEC.BMP
SHARE/EXAMPLES/EXAMPLE.JPG
SHARE/EXAMPLES/EXAMPLE.GIF
```

## USERS

每个账户对应一个目录：

```text
USERS/<username>/
```

用户目录由 AUTH 创建，初始包含：

```text
desktop/
documents/
downloads/
photos/
music/
```

用户目录归用户所有，默认权限 `0700`。

## SYSTEM/CONFIG

系统配置与安全数据：

```text
SYSTEM/CONFIG/IME.DAT    输入法词库
SYSTEM/CONFIG/PERM.DB    VFS 权限旁路表
SYSTEM/CONFIG/USER.DAT   AUTH 账户表
SYSTEM/CONFIG/USER.KEY   AUTH 完整性密钥
```

`USER.DAT`、`USER.KEY`、`PERM.DB` 默认仅 root 可读写；普通进程通过 AUTH 服务
访问账户数据，不直接解析这些文件。

## SHELL 查找路径

系统默认 `PATH`：

```text
SYS:/SYSTEM/BIN;SYS:/SYSTEM/TOOLS;SYS:/APPS;SYS:/SYSTEM/DEV
```

SHELL 支持分号或冒号分隔的搜索路径。显式包含卷符或分隔符的命令按原路径执行。

## 迁移对照

| 旧路径 | 新路径 |
|---|---|
| `SYS:/INIT` | `SYS:/SYSTEM/BIN/INIT` |
| `SYS:/IDLE` | `SYS:/SYSTEM/BIN/IDLE` |
| `SYS:/SHELL` | `SYS:/SYSTEM/BIN/SHELL` |
| `SYS:/WM` | `SYS:/SYSTEM/BIN/WM` |
| `SYS:/DESKTOP` | `SYS:/SYSTEM/BIN/DESKTOP` |
| `SYS:/TERM` | `SYS:/SYSTEM/BIN/TERM` |
| `SYS:/LOGON` | `SYS:/SYSTEM/BIN/LOGON` |
| `SYS:/AUTHD` | `SYS:/SYSTEM/BIN/AUTHD` |
| `SYS:/DHCPCLIENT` | `SYS:/SYSTEM/BIN/DHCPCLIENT` |
| `SYS:/CAT` | `SYS:/SYSTEM/TOOLS/CAT` |
| `SYS:/CALC` | `SYS:/APPS/CALC` |
| `SYS:/UNIFONT.HEX` | `SYS:/SYSTEM/FONTS/UNIFONT.HEX` |
| `SYS:/IME.DAT` | `SYS:/SYSTEM/CONFIG/IME.DAT` |
| `SYS:/USER.DAT` | `SYS:/SYSTEM/CONFIG/USER.DAT` |
| `SYS:/USER.KEY` | `SYS:/SYSTEM/CONFIG/USER.KEY` |
| `SYS:/PERM.DB` | `SYS:/SYSTEM/CONFIG/PERM.DB` |
| `SYS:/LIBMATH.SO` | `SYS:/SYSTEM/LIB/LIBMATH.SO` |
| `SYS:/background.bmp` | `SYS:/SHARE/BACKGROUND.BMP` |
| `SYS:/TCC` | `SYS:/SYSTEM/DEV/TCC` |

## 兼容性边界

- 系统镜像必须按新布局生成；旧镜像不会自动迁移。
- 读取失败时，系统不会在根目录创建兼容副本，避免重新退化成扁平根目录。
- `USERS/<username>` 内部目录名保持小写，以兼容已有账户和桌面路径。

## SYS 盘识别

`SYS:` 不再由“第一个 FAT32 分区”决定。

系统卷必须同时满足：

```text
FAT32 可挂载
SYSTEM/VERSION 文件存在且以 "HELIUMOS" 开头
SYSTEM/BIN/INIT 存在
```

镜像生成时会给 FAT32 写入卷标：

```text
HELIUMOS
```

并生成：

```text
SYS:/SYSTEM/VERSION
```

内容为：

```text
HELIUMOS
LAYOUT=1
```

### 卷身份

卷表同时记录：

```text
FAT32 BPB volume_id
FAT32 volume label
MBR disk signature
GPT disk GUID
GPT partition unique GUID
partition start LBA / sector count
```

这样不会只依赖 FAT serial；同一份镜像复制成多个盘时，分区表身份仍然可以辅助区分。

### 选择顺序

```text
1. 带 SYSTEM/VERSION + SYSTEM/BIN/INIT 的 HELIUMOS 卷标卷
2. 唯一一个带上述根标记的卷
3. 多个无标签候选 -> panic / rescue，不自动选择
4. 没有候选 -> panic，并报告缺失 marker 或 INIT
```

启动日志会打印每个候选：

```text
[SYS] candidate disk=0 scheme=MBR lba=2048 sectors=... serial=... label='...' marker=0
[SYS] candidate disk=1 scheme=GPT lba=... serial=... label='HELIUMOS' marker=1
[SYS] selected 'SYS' serial=... label='HELIUMOS' lba=...
```

### 为什么不直接取第一个 FAT32

以下情况都会导致错误挂载：

- 机器上先插了一块普通 FAT32 U 盘；
- 系统盘不是 AHCI/IDE 枚举顺序中的第一块；
- 多系统盘、备份盘同时存在；
- 启动盘被复制或换插槽。

因此 SYS 选择必须以卷身份和根标记为准。
