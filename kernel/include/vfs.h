#ifndef VFS_H
#define VFS_H

#include <stdint.h>
#include <fs.h>
#include <path.h>

/*
 * VFS 权限层
 *
 * 设计要点：
 *   - FAT32 没有 inode 概念，VFS 在内存中建立 inode 缓存，用
 *     (卷名, 规范化路径) 作为键，并为每个 inode 分配稳定的 ino 号。
 *   - 属主 UID / 属组 GID / rwx 权限位保存在旁路文件
 *     SYS:/SYSTEM/CONFIG/PERM.DB，
 *     按 ino 索引（记录里同时保存路径，便于重建/调试）。
 *   - 所有权限判断都在本层完成，底层 FS 只负责数据读写。
 */

#define VFS_UID_ROOT 0
#define VFS_GID_ROOT 0
#define VFS_GROUPS_MAX 8

/* 访问掩码 */
#define VFS_R 4
#define VFS_W 2
#define VFS_X 1

/* mode 特殊位（Unix 风格） */
#define VFS_S_ISUID 04000
#define VFS_S_ISGID 02000
#define VFS_S_ISVTX 01000

/* 默认权限：镜像内已有文件默认可读可执行；新建普通文件 0644。 */
#define VFS_MODE_SYS_DEFAULT 0755
#define VFS_MODE_FILE_DEFAULT 0644
#define VFS_MODE_DIR_DEFAULT 0755
#define VFS_MODE_TMP_DEFAULT 01777   /* /TMP: 所有用户可写，仅属主/root 可删 */

/* 当前进程凭证（用于权限判断） */
struct vfs_cred {
    uint16_t euid;
    uint16_t egid;
    uint16_t groups[VFS_GROUPS_MAX];
    uint8_t  ngroups;
};

/* 供 stat 类系统调用返回的元数据 */
struct vfs_stat {
    uint32_t ino;
    uint32_t size;
    uint16_t uid;
    uint16_t gid;
    uint16_t mode;
    uint16_t reserved;
};

void vfs_init(void);

/* 带权限检查的文件/目录操作（供系统调用层调用） */
fd_t vfs_open(const char *path, int flags);
fd_t vfs_opendir(const char *path);
int  vfs_unlink(const char *path);
int  vfs_mkdir(const char *path);
int  vfs_rmdir(const char *path);
int  vfs_rename(const char *old_path, const char *new_path);
int  vfs_chdir(const char *path);

/* 权限元数据操作 */
int  vfs_chmod(const char *path, uint16_t mode);
int  vfs_chown(const char *path, int uid, int gid);
int  vfs_chgrp(const char *path, int gid);
int  vfs_stat_path(const char *path, struct vfs_stat *out);

/* spawn 前检查执行权限，并返回文件属主/setuid 信息 */
int  vfs_check_exec(const char *path, uint16_t *uid, uint16_t *gid,
                    uint16_t *mode);

#endif
