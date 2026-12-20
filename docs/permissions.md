# HeliumOS 权限系统规范

本文档描述 **HeliumOS 当前实际实现** 的用户、凭证、文件权限、认证令牌和 syscall 约定。

> 重要：HeliumOS 的权限系统是 **POSIX 风格 + HeliumOS 原生内核对象** 的混合模型。  
> 它不是 Linux 权限系统的二进制兼容层，也不是完整 POSIX `stat/passwd/shadow/PAM` 实现。  
> 新代码必须使用本文列出的 HeliumOS 接口，不能把 Linux 的 syscall 编号、`O_*` flags、
> `/etc/passwd` 或 `struct stat` ABI 直接带进来。

## 1. 术语

| 名称 | 含义 |
|---|---|
| `uid/gid` | 进程的真实用户/组 ID |
| `euid/egid` | 权限检查使用的有效用户/组 ID |
| `root` | UID/GID 0，VFS 权限检查中拥有绕过权限 |
| `nobody` | UID/GID 65534，登录终端 LOGON 使用的低权限账户 |
| `token` | 内核登录令牌对象，记录一次成功登录的 uid/gid/groups |
| `AUTH` | 用户态认证服务，负责账户库和密码校验 |
| `PERM.DB` | VFS 的权限元数据旁路文件，不是用户 API |
| `mode` | Unix 风格 `rwx` 位，当前支持 setuid/setgid 位 |

普通账户 UID 从 `1000` 开始；账户库最多 16 个账户。

## 2. 凭证来源

进程凭证不是从环境变量或用户名推导出来的，而是由内核 `struct task` 保存：

```text
uid/gid      真实身份
euid/egid    权限检查身份
groups[]     附加组
```

登录流程：

```text
AUTH 校验用户名/密码
  -> 内核签发 login_token
  -> token 句柄交给 LOGON
  -> LOGON 转交 INIT
  -> DESKTOP 从 token 派生 uid/gid/groups
```

`spawn()` 时子进程默认继承父进程的 token；token 也可以由 AUTH 通过
`SYS_TOKEN_GRANT` 授予指定进程。

## 3. 权限模型

### 3.1 访问位

| 常量 | 值 | 含义 |
|---|---:|---|
| `VFS_R` | 4 | 读 |
| `VFS_W` | 2 | 写 |
| `VFS_X` | 1 | 执行/目录穿越 |

`mode` 使用 Unix 风格的 owner/group/other 三组位：

```text
bits 8..6   owner
bits 5..3   group
bits 2..0   other
```

当前还支持：

```text
VFS_S_ISUID  04000
VFS_S_ISGID  02000
VFS_S_ISVTX  01000   /* sticky 目录：非目录属主/root 只能删改自己的目录项 */
```

### 3.2 检查顺序

VFS 对路径操作按以下顺序检查：

1. 路径中每一级目录需要 `X` 位；
2. 文件本身按 `euid`、`egid`/附加组、other 选择权限位；
3. `euid == 0` 直接允许；
4. 创建/删除/重命名还要求父目录 `W|X`。

### 3.3 当前 VFS 边界

当前 VFS 是 **FAT32 的权限适配层**：

- 数据在 FAT32；
- inode/uid/gid/mode 在内存缓存和 `SYS:/SYSTEM/CONFIG/PERM.DB`；
- 不支持符号链接、硬链接、ACL、完整 POSIX inode 语义；
- 当前 inode 以 `(volume, normalized path)` 为键，路径变化会影响权限记录的稳定性；
- `PERM.DB` 是内部实现细节，用户程序不得直接读写。

## 4. 账户数据

### 4.1 账户库

由 AUTH 独占：

```text
SYS:/SYSTEM/CONFIG/USER.DAT  账户表 v3，多账户、HMAC 完整性保护
SYS:/SYSTEM/CONFIG/USER.KEY  HMAC 完整性密钥
```

AUTH 是唯一读取/修改账户库的服务。LOGON 以 `nobody` 运行，只收集凭据，
通过匿名管道交给 AUTH，不接触 `USER.DAT`。

账户表包含：

```text
uid, gid, username, salt, PBKDF2-HMAC-SHA256 verifier,
fail_count, lock_until, record HMAC
```

登录失败达到阈值后锁定，锁定时长按指数退避。

### 4.2 权限元数据

`SYS:/SYSTEM/CONFIG/PERM.DB` 是 VFS 内部旁路文件：

```text
magic/version/count
每条记录：ino, uid, gid, mode, volume, path
```

默认权限：

```text
系统镜像文件   0755 root
普通新建文件   0644 当前 euid/egid
新建目录       0755 当前 euid/egid
USER.DAT/USER.KEY/PERM.DB  0600 root
```

不要依赖 `PERM.DB` 的二进制格式；它不是 ABI。

## 5. HeliumOS syscall 语法

所有 syscall 都通过 `user/libc/include/syscall.h` 调用。错误返回负 errno
（例如 `-2 = ENOENT`、`-28 = EACCES`），成功通常返回 `0` 或非负句柄/字节数。

### 5.1 权限与凭证

| syscall | 参数 | 返回/说明 |
|---|---|---|
| `SYS_GETRANDOM` | `(void *buf, uint32_t n)` | 返回随机字节数；单次最多 4096 |
| `SYS_CHMOD` | `(const char *path, uint16_t mode)` | 修改 mode，owner 或 root |
| `SYS_CHOWN` | `(const char *path, int uid, int gid)` | `uid/gid=-1` 表示不修改；仅 root |
| `SYS_CHGRP` | `(const char *path, int gid)` | 兼容入口；新代码优先用 `SYS_CHOWN(path,-1,gid)` |
| `SYS_VFS_STAT` | `(const char *path, struct vfs_stat *out)` | 返回 HeliumOS 的 `vfs_stat`，不是 Linux `struct stat` |
| `SYS_GETCRED` | `(struct task_cred_info *out)` | 获取当前进程 uid/euid/gid/egid/groups |
| `SYS_AUTH_ISSUE` | `(uid, gid, groups_ptr, ngroups)` | 需 `CAP_AUTH_SERVICE`，返回 token 句柄 |
| `SYS_TOKEN_GRANT` | `(int handle, uint32_t target_pid)` | 将 token 句柄授予目标进程 |
| `SYS_TOKEN_CLOSE` | `(int handle)` | 关闭当前进程的 token 句柄 |

对应的用户态包装名：

```c
sys_getrandom(buf, n);
vfs_chmod(path, mode);
vfs_chown(path, uid, gid);
vfs_chgrp(path, gid);       /* 兼容入口 */
vfs_stat(path, &st);
getcred(&cred);
sys_auth_issue(uid, gid, groups, ngroups);
sys_token_grant(handle, pid);
sys_token_close(handle);
```

### 5.2 已有文件 syscall

文件路径操作仍使用原有接口：

```text
SYS_FS_OPEN / SYS_FS_OPENDIR / SYS_FS_UNLINK / SYS_FS_MKDIR
SYS_FS_RMDIR / SYS_FS_RENAME / SYS_FS_READ / SYS_FS_WRITE
SYS_FS_SEEK / SYS_FS_CLOSE / SYS_FS_FSTAT / SYS_FS_TRUNCATE
```

这些接口现在经由 VFS 做路径权限检查；`SYS_FS_READ/WRITE` 使用已打开句柄。

### 5.3 打开 flags

HeliumOS 的 `FS_O_*` 值不是 Linux `O_*` 值：

```c
#define FS_O_RDONLY 0x01
#define FS_O_WRONLY 0x02
#define FS_O_RDWR   0x03
#define FS_O_CREAT  0x04
#define FS_O_TRUNC  0x08
#define FS_O_APPEND 0x10
```

**不要把 Linux 的 `O_RDONLY=0`、`O_CREAT=0x40`、`O_TRUNC=0x200` 直接传给内核。**
用户程序应使用 `user/libc/include/fcntl.h` 中的 `open()` 或 `FS_O_*`。

## 6. 用户态使用示例

### 6.1 查看自己的凭证

```c
#include "syscall.h"

struct task_cred_info cred;
if (getcred(&cred) == 0) {
    /* cred.uid / cred.euid / cred.gid / cred.egid */
}
```

### 6.2 修改权限

```c
vfs_chmod("SYS:/USERS/alice/file.txt", 0600);
vfs_chown("SYS:/USERS/alice/file.txt", 1000, 1000);
```

### 6.3 路径 stat

```c
struct vfs_stat st;
if (vfs_stat("SYS:/USERS/alice/file.txt", &st) == 0) {
    /* st.uid, st.gid, st.mode, st.size, st.ino */
}
```

注意：`vfs_stat` 是 HeliumOS 接口，不是 POSIX `stat()`；`ino` 也不是持久稳定
inode 号。

## 7. 认证服务约定

- 只有 INIT 能以 root + `CAP_AUTH_SERVICE` 启动 AUTH。
- 普通进程即使拥有 `CAP_SPAWN_SYS` 也不能自动获得 `CAP_AUTH_SERVICE`。
- AUTH 与 LOGON/INIT 之间的通道使用匿名管道和精确句柄继承，不使用可猜名字。
- 新代码不要自行创建可全局命名的认证 pipe，也不要把密码写入环境变量、日志或共享内存。

## 8. 与 Linux/POSIX 的对照

| 项目 | HeliumOS | Linux/POSIX |
|---|---|---|
| syscall 编号 | `SYS_*` 自定义 | Linux 数字 ABI |
| open flags | `FS_O_*` | `O_*` |
| stat | `SYS_VFS_STAT` + `struct vfs_stat` | `stat` + `struct stat` |
| 账户库 | `SYS:/SYSTEM/CONFIG/USER.DAT` + AUTH | `/etc/passwd` + `/etc/shadow` + PAM |
| 权限元数据 | FAT32 + `PERM.DB` | inode mode/uid/gid |
| 特权模型 | capabilities + uid/gid + token | uid/gid + capabilities |
| root 绕过 | `euid==0` | 通常 `CAP_DAC_OVERRIDE` 等 |

**不能把两个体系混用：**

- 不要把 Linux `O_*` 直接传给 `SYS_FS_OPEN`；
- 不要假设 `struct vfs_stat` 和 `struct stat` 布局一致；
- 不要假设 `SYS_*` 编号与 Linux syscall 编号一致；
- 不要在应用里直接解析 `USER.DAT` / `PERM.DB`；
- 不要用环境变量注入身份，身份只能来自 token/内核凭证。

## 9. 已知限制

- 账户库最多 16 个账户，UID/GID 为 16 位；
- VFS inode 缓存最多 512 项；
- `PERM.DB` 没有独立的 HMAC/事务日志，当前只适合本地单机模型；
- FAT32 不提供原生 inode/ACL；`PERM.DB` 是兼容层；
- 当前没有完整 ACL、符号链接、硬链接、完整 sticky 位语义；
- 文件写入没有自动清除 setuid/setgid 的完整保护；
- AUTH 自身是 root 服务，是安全边界内的核心攻击面。

新增权限相关功能时，应先更新本文档，再修改 syscall/ABI，避免把临时实现变成
未记录的“事实标准”。
