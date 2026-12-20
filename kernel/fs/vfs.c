#include <vfs.h>
#include <task.h>
#include <volume.h>
#include <fat32.h>
#include <errno.h>
#include <printf.h>
#include <string.h>

/*
 * 权限元数据旁路文件格式（小端）：
 *
 *   header:
 *     u32 magic   = 'HPRM'
 *     u32 version = 1
 *     u32 count
 *   record (count 条，变长):
 *     u32 ino
 *     u16 uid
 *     u16 gid
 *     u16 mode          (rwx + setuid/setgid)
 *     u16 vol_len
 *     u16 path_len
 *     u8  vol[vol_len]  (不含 '\0')
 *     u8  path[path_len](卷内绝对路径，不含 '\0')
 *
 * 记录按 ino 索引；路径同时保存，便于校验与调试。
 */
#define VFS_PERM_PATH "SYS:/SYSTEM/CONFIG/PERM.DB"
#define VFS_PERM_MAGIC 0x4D525048u   /* "HPRM" */
#define VFS_PERM_VERSION 1u
#define VFS_INODE_MAX 512
#define VFS_REC_HDR_SIZE 14

struct vfs_inode {
    uint8_t  used;
    uint8_t  persisted;       /* 是否已写入 SYS:/SYSTEM/CONFIG/PERM.DB */
    uint32_t ino;
    char     vol[VOL_NAME_LEN];
    char     path[PATH_MAX_LEN];
    uint16_t uid;
    uint16_t gid;
    uint16_t mode;
};

static struct vfs_inode g_inodes[VFS_INODE_MAX];
static uint32_t g_next_ino = 1;
static int g_loaded = 0;

/* ---------- 基础工具 ---------- */

static int read_full(fd_t fd, void *buf, uint32_t n) {
    uint8_t *p = (uint8_t*)buf;
    uint32_t got = 0;
    while (got < n) {
        int r = fs_read(fd, p + got, n - got);
        if (r <= 0) return (int)got;
        got += (uint32_t)r;
    }
    return (int)got;
}

static int write_full(fd_t fd, const void *buf, uint32_t n) {
    const uint8_t *p = (const uint8_t*)buf;
    uint32_t sent = 0;
    while (sent < n) {
        int r = fs_write(fd, p + sent, n - sent);
        if (r <= 0) return -1;
        sent += (uint32_t)r;
    }
    return 0;
}

static void put_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint16_t get_u16(const uint8_t *p) {
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int is_dir_path(const char *volname, const char *path) {
    struct volume *v = volume_lookup(volname);
    if (!v || v->fs_type != VOL_FS_FAT32) return 0;
    return fat32_is_dir((struct fat32_volume*)v->fs_private, path) ? 1 : 0;
}

/* 该路径是否已存在：返回 1/0，错误返回负错误码。 */
static int path_exists(const char *path) {
    fd_t fd = fs_open(path, FS_O_RDONLY);
    if (fd >= 0) {
        fs_close(fd);
        return 1;
    }
    if (fd == ENOENT) return 0;
    if (fd == EISDIR) return 1;
    return fd;
}

/* ---------- inode 缓存 ---------- */

static struct vfs_inode *inode_find(const char *volname, const char *path) {
    for (int i = 0; i < VFS_INODE_MAX; i++) {
        struct vfs_inode *in = &g_inodes[i];
        if (!in->used) continue;
        if (strcmp(in->vol, volname) == 0 && strcmp(in->path, path) == 0)
            return in;
    }
    return NULL;
}

static struct vfs_inode *inode_alloc(void) {
    for (int i = 0; i < VFS_INODE_MAX; i++) {
        if (!g_inodes[i].used) {
            memset(&g_inodes[i], 0, sizeof(g_inodes[i]));
            g_inodes[i].used = 1;
            g_inodes[i].ino = g_next_ino++;
            return &g_inodes[i];
        }
    }
    return NULL;
}

/* 默认权限：旁路文件/凭据文件 0600 root；其余镜像文件 0755 root。 */
static uint16_t default_mode(const char *volname, const char *path) {
    if (strcmp(path, "/SYSTEM/CONFIG/PERM.DB") == 0 ||
        strcmp(path, "/SYSTEM/CONFIG/USER.DAT") == 0 ||
        strcmp(path, "/SYSTEM/CONFIG/USER.KEY") == 0)
        return 0600;
    /* 共享临时目录：普通用户可创建/修改自己的临时文件，sticky 限制删除。 */
    if (strcmp(path, "/TMP") == 0) return VFS_MODE_TMP_DEFAULT;
    if (is_dir_path(volname, path)) return VFS_MODE_DIR_DEFAULT;
    return VFS_MODE_SYS_DEFAULT;
}

/* 取 inode；不存在则创建默认条目（不落盘，直到被 chmod/chown/创建）。 */
static struct vfs_inode *inode_get(const char *volname, const char *path) {
    struct vfs_inode *in = inode_find(volname, path);
    if (in) return in;
    in = inode_alloc();
    if (!in) return NULL;
    strncpy(in->vol, volname, VOL_NAME_LEN - 1);
    in->vol[VOL_NAME_LEN - 1] = '\0';
    strncpy(in->path, path, PATH_MAX_LEN - 1);
    in->path[PATH_MAX_LEN - 1] = '\0';
    in->uid = VFS_UID_ROOT;
    in->gid = VFS_GID_ROOT;
    in->mode = default_mode(volname, path);
    in->persisted = 0;
    return in;
}

/* 新建文件/目录时登记属主并落盘。 */
static void inode_adopt(const char *volname, const char *path,
                        uint16_t uid, uint16_t gid, uint16_t mode) {
    struct vfs_inode *in = inode_find(volname, path);
    if (!in) in = inode_alloc();
    if (!in) return;
    strncpy(in->vol, volname, VOL_NAME_LEN - 1);
    in->vol[VOL_NAME_LEN - 1] = '\0';
    strncpy(in->path, path, PATH_MAX_LEN - 1);
    in->path[PATH_MAX_LEN - 1] = '\0';
    in->uid = uid;
    in->gid = gid;
    in->mode = mode;
    in->persisted = 1;
}

static void inode_remove(const char *volname, const char *path) {
    struct vfs_inode *in = inode_find(volname, path);
    if (!in) return;
    in->used = 0;
}

/* ---------- PERM.DB 读写 ---------- */

static void perm_load(void) {
    fd_t fd = fs_open(VFS_PERM_PATH, FS_O_RDONLY);
    if (fd < 0) return;

    uint8_t hdr[12];
    if (read_full(fd, hdr, sizeof(hdr)) != (int)sizeof(hdr) ||
        get_u32(hdr) != VFS_PERM_MAGIC ||
        get_u32(hdr + 4) != VFS_PERM_VERSION) {
        fs_close(fd);
        kprintf("[VFS] PERM.DB header invalid, ignored\n");
        return;
    }

    uint32_t count = get_u32(hdr + 8);
    for (uint32_t i = 0; i < count; i++) {
        uint8_t rec[VFS_REC_HDR_SIZE];
        if (read_full(fd, rec, sizeof(rec)) != (int)sizeof(rec)) break;
        uint32_t ino = get_u32(rec);
        uint16_t uid = get_u16(rec + 4);
        uint16_t gid = get_u16(rec + 6);
        uint16_t mode = get_u16(rec + 8);
        uint16_t vl = get_u16(rec + 10);
        uint16_t pl = get_u16(rec + 12);
        if (vl == 0 || vl >= VOL_NAME_LEN || pl == 0 || pl >= PATH_MAX_LEN)
            break;

        char vol[VOL_NAME_LEN];
        char path[PATH_MAX_LEN];
        if (read_full(fd, vol, vl) != (int)vl) break;
        if (read_full(fd, path, pl) != (int)pl) break;
        vol[vl] = '\0';
        path[pl] = '\0';

        struct vfs_inode *in = inode_find(vol, path);
        if (!in) in = inode_alloc();
        if (!in) break;
        strncpy(in->vol, vol, VOL_NAME_LEN - 1);
        in->vol[VOL_NAME_LEN - 1] = '\0';
        strncpy(in->path, path, PATH_MAX_LEN - 1);
        in->path[PATH_MAX_LEN - 1] = '\0';
        in->ino = ino;
        in->uid = uid;
        in->gid = gid;
        in->mode = mode;
        in->persisted = 1;
        if (ino >= g_next_ino) g_next_ino = ino + 1;
    }
    fs_close(fd);
}

static int perm_save(void) {
    uint32_t count = 0;
    for (int i = 0; i < VFS_INODE_MAX; i++)
        if (g_inodes[i].used && g_inodes[i].persisted) count++;

    fd_t fd = fs_open(VFS_PERM_PATH,
                      FS_O_WRONLY | FS_O_CREAT | FS_O_TRUNC);
    if (fd < 0) return fd;

    uint8_t hdr[12];
    put_u32(hdr, VFS_PERM_MAGIC);
    put_u32(hdr + 4, VFS_PERM_VERSION);
    put_u32(hdr + 8, count);
    if (write_full(fd, hdr, sizeof(hdr)) < 0) { fs_close(fd); return EIO; }

    for (int i = 0; i < VFS_INODE_MAX; i++) {
        struct vfs_inode *in = &g_inodes[i];
        if (!in->used || !in->persisted) continue;
        uint16_t vl = (uint16_t)strlen(in->vol);
        uint16_t pl = (uint16_t)strlen(in->path);
        uint8_t rec[VFS_REC_HDR_SIZE];
        put_u32(rec, in->ino);
        put_u16(rec + 4, in->uid);
        put_u16(rec + 6, in->gid);
        put_u16(rec + 8, in->mode);
        put_u16(rec + 10, vl);
        put_u16(rec + 12, pl);
        if (write_full(fd, rec, sizeof(rec)) < 0 ||
            write_full(fd, in->vol, vl) < 0 ||
            write_full(fd, in->path, pl) < 0) {
            fs_close(fd);
            return EIO;
        }
    }
    fs_close(fd);
    return OK;
}

static void ensure_loaded(void) {
    if (g_loaded) return;
    g_loaded = 1;
    perm_load();
}

void vfs_init(void) {
    memset(g_inodes, 0, sizeof(g_inodes));
    g_next_ino = 1;
    g_loaded = 0;
}

/* ---------- 凭证与权限判断 ---------- */

static void current_cred(struct vfs_cred *cred) {
    struct task *t = get_current_task();
    memset(cred, 0, sizeof(*cred));
    if (!t) {
        cred->euid = VFS_UID_ROOT;
        cred->egid = VFS_GID_ROOT;
        cred->ngroups = 1;
        cred->groups[0] = VFS_GID_ROOT;
        return;
    }
    cred->euid = t->euid;
    cred->egid = t->egid;
    cred->ngroups = t->ngroups;
    if (cred->ngroups > VFS_GROUPS_MAX) cred->ngroups = VFS_GROUPS_MAX;
    for (int i = 0; i < cred->ngroups; i++) cred->groups[i] = t->groups[i];
}

static int cred_in_group(const struct vfs_cred *cred, uint16_t gid) {
    if (cred->egid == gid) return 1;
    for (int i = 0; i < cred->ngroups; i++)
        if (cred->groups[i] == gid) return 1;
    return 0;
}

/*
 * 访问检查顺序（Unix 风格）：
 *   1. EUID == 0（root）→ 允许
 *   2. EUID == inode.uid → owner 位
 *   3. EGID 或附加组 == inode.gid → group 位
 *   4. 否则 → other 位
 */
static int inode_perm(const struct vfs_inode *in,
                      const struct vfs_cred *cred, int mask) {
    int bits;
    if (cred->euid == VFS_UID_ROOT) return OK;
    if (cred->euid == in->uid) {
        bits = (in->mode >> 6) & 7;
    } else if (cred_in_group(cred, in->gid)) {
        bits = (in->mode >> 3) & 7;
    } else {
        bits = in->mode & 7;
    }
    return ((bits & mask) == mask) ? OK : EACCES;
}

/* 对路径中的每一级目录要求 x 位。 */
static int check_traverse(const char *volname, const char *path,
                          const struct vfs_cred *cred) {
    int n = (int)strlen(path);
    int last = -1;
    for (int i = n - 1; i > 0; i--) {
        if (path[i] == '/') { last = i; break; }
    }
    if (last < 0) return OK;

    struct vfs_inode *root = inode_get(volname, "/");
    if (root) {
        int r = inode_perm(root, cred, VFS_X);
        if (r != OK) return r;
    }

    char prefix[PATH_MAX_LEN];
    int len = 0;
    for (int i = 0; i < last && len < PATH_MAX_LEN - 1; i++) {
        prefix[len++] = path[i];
        if (path[i] == '/' && i > 0) {
            prefix[len] = '\0';
            struct vfs_inode *in = inode_get(volname, prefix);
            if (!in) return ENOMEM;
            int r = inode_perm(in, cred, VFS_X);
            if (r != OK) return r;
        }
    }
    return OK;
}

/* 父目录上的 w+x 检查（创建/删除/重命名）。 */
static int check_parent_write(const char *volname, const char *path,
                              const struct vfs_cred *cred) {
    char parent[PATH_MAX_LEN];
    int n = (int)strlen(path);
    int cut = 0;
    for (int i = n - 1; i > 0; i--) {
        if (path[i] == '/') { cut = i; break; }
    }
    if (cut <= 0) {
        strcpy(parent, "/");
    } else {
        if (cut >= PATH_MAX_LEN) return ENAMETOOLONG;
        memcpy(parent, path, (uint32_t)cut);
        parent[cut] = '\0';
    }
    struct vfs_inode *in = inode_get(volname, parent);
    if (!in) return ENOMEM;
    return inode_perm(in, cred, VFS_W | VFS_X);
}

/* sticky 目录（如 /TMP 01777）：非 root 且非目录属主时，只能删除/改名
 * 自己拥有的目录项。 */
static int check_sticky(const char *volname, const char *path,
                        const struct vfs_cred *cred) {
    if (cred->euid == VFS_UID_ROOT) return OK;

    char parent[PATH_MAX_LEN];
    int n = (int)strlen(path);
    int cut = 0;
    for (int i = n - 1; i > 0; i--) {
        if (path[i] == '/') { cut = i; break; }
    }
    if (cut <= 0) {
        strcpy(parent, "/");
    } else {
        if (cut >= PATH_MAX_LEN) return ENAMETOOLONG;
        memcpy(parent, path, (uint32_t)cut);
        parent[cut] = '\0';
    }

    struct vfs_inode *p = inode_get(volname, parent);
    if (!p || !(p->mode & VFS_S_ISVTX)) return OK;   /* 非 sticky 目录 */
    if (cred->euid == p->uid) return OK;             /* 目录属主 */

    struct vfs_inode *child = inode_find(volname, path);
    if (child && cred->euid == child->uid) return OK; /* 文件属主 */
    return EPERM;
}

/* ---------- 文件操作 ---------- */

fd_t vfs_open(const char *path, int flags) {
    ensure_loaded();

    struct resolved_path rp;
    int rr = resolve_path(path, &rp);
    if (rr != OK) return rr;

    struct vfs_cred cred;
    current_cred(&cred);

    int exists = path_exists(path);
    if (exists < 0) return exists;

    if (!exists) {
        if (!(flags & FS_O_CREAT)) return ENOENT;
        int pr = check_parent_write(rp.vol->name, rp.path, &cred);
        if (pr != OK) return pr;
    } else {
        int need = 0;
        if (flags & FS_O_RDONLY) need |= VFS_R;
        if (flags & FS_O_WRONLY) need |= VFS_W;
        if (flags & FS_O_TRUNC) need |= VFS_W;
        if (flags & FS_O_APPEND) need |= VFS_W;
        if (need) {
            struct vfs_inode *in = inode_get(rp.vol->name, rp.path);
            if (!in) return ENOMEM;
            int tr = check_traverse(rp.vol->name, rp.path, &cred);
            if (tr != OK) return tr;
            int pr = inode_perm(in, &cred, need);
            if (pr != OK) return pr;
        }
    }

    fd_t fd = fs_open(path, flags);
    if (fd >= 0 && !exists && (flags & FS_O_CREAT)) {
        uint16_t mode = VFS_MODE_FILE_DEFAULT;
        if (strcmp(rp.path, "/SYSTEM/CONFIG/USER.DAT") == 0 ||
            strcmp(rp.path, "/SYSTEM/CONFIG/USER.KEY") == 0 ||
            strcmp(rp.path, "/SYSTEM/CONFIG/PERM.DB") == 0)
            mode = 0600;
        inode_adopt(rp.vol->name, rp.path, cred.euid, cred.egid, mode);
        perm_save();
    }
    return fd;
}

fd_t vfs_opendir(const char *path) {
    ensure_loaded();

    struct resolved_path rp;
    int rr = resolve_path(path, &rp);
    if (rr != OK) return rr;

    int exists = path_exists(path);
    if (exists < 0) return exists;
    if (!exists) return ENOENT;

    struct vfs_cred cred;
    current_cred(&cred);
    struct vfs_inode *in = inode_get(rp.vol->name, rp.path);
    if (!in) return ENOMEM;
    int tr = check_traverse(rp.vol->name, rp.path, &cred);
    if (tr != OK) return tr;
    int pr = inode_perm(in, &cred, VFS_R);
    if (pr != OK) return pr;
    return fs_opendir(path);
}

int vfs_unlink(const char *path) {
    ensure_loaded();
    struct resolved_path rp;
    int rr = resolve_path(path, &rp);
    if (rr != OK) return rr;

    struct vfs_cred cred;
    current_cred(&cred);
    int pr = check_parent_write(rp.vol->name, rp.path, &cred);
    if (pr != OK) return pr;
    pr = check_sticky(rp.vol->name, rp.path, &cred);
    if (pr != OK) return pr;

    int rc = fs_unlink(path);
    if (rc == OK) {
        inode_remove(rp.vol->name, rp.path);
        perm_save();
    }
    return rc;
}

int vfs_mkdir(const char *path) {
    ensure_loaded();
    struct resolved_path rp;
    int rr = resolve_path(path, &rp);
    if (rr != OK) return rr;

    struct vfs_cred cred;
    current_cred(&cred);
    int pr = check_parent_write(rp.vol->name, rp.path, &cred);
    if (pr != OK) return pr;

    int rc = fs_mkdir(path);
    if (rc == OK) {
        inode_adopt(rp.vol->name, rp.path, cred.euid, cred.egid,
                    VFS_MODE_DIR_DEFAULT);
        perm_save();
    }
    return rc;
}

int vfs_rmdir(const char *path) {
    ensure_loaded();
    struct resolved_path rp;
    int rr = resolve_path(path, &rp);
    if (rr != OK) return rr;

    struct vfs_cred cred;
    current_cred(&cred);
    int pr = check_parent_write(rp.vol->name, rp.path, &cred);
    if (pr != OK) return pr;
    pr = check_sticky(rp.vol->name, rp.path, &cred);
    if (pr != OK) return pr;

    int rc = fs_rmdir(path);
    if (rc == OK) {
        inode_remove(rp.vol->name, rp.path);
        perm_save();
    }
    return rc;
}

int vfs_rename(const char *old_path, const char *new_path) {
    ensure_loaded();
    struct resolved_path old_rp, new_rp;
    int rr = resolve_path(old_path, &old_rp);
    if (rr != OK) return rr;
    rr = resolve_path(new_path, &new_rp);
    if (rr != OK) return rr;

    struct vfs_cred cred;
    current_cred(&cred);
    int pr = check_parent_write(old_rp.vol->name, old_rp.path, &cred);
    if (pr != OK) return pr;
    pr = check_sticky(old_rp.vol->name, old_rp.path, &cred);
    if (pr != OK) return pr;
    pr = check_parent_write(new_rp.vol->name, new_rp.path, &cred);
    if (pr != OK) return pr;
    /* 覆盖 sticky 目录中的已有目标时，同样要求目标属主或目录属主。 */
    if (path_exists(new_path) == 1) {
        pr = check_sticky(new_rp.vol->name, new_rp.path, &cred);
        if (pr != OK) return pr;
    }

    int rc = fs_rename(old_path, new_path);
    if (rc == OK) {
        struct vfs_inode *in = inode_find(old_rp.vol->name, old_rp.path);
        if (in) {
            strncpy(in->path, new_rp.path, PATH_MAX_LEN - 1);
            in->path[PATH_MAX_LEN - 1] = '\0';
        }
        struct vfs_inode *dst = inode_find(new_rp.vol->name, new_rp.path);
        if (dst && dst != in) dst->used = 0;
        perm_save();
    }
    return rc;
}

int vfs_chdir(const char *path) {
    ensure_loaded();
    struct resolved_path rp;
    int rr = resolve_path(path, &rp);
    if (rr != OK) return rr;

    struct vfs_cred cred;
    current_cred(&cred);
    int tr = check_traverse(rp.vol->name, rp.path, &cred);
    if (tr != OK) return tr;
    struct vfs_inode *in = inode_get(rp.vol->name, rp.path);
    if (!in) return ENOMEM;
    int pr = inode_perm(in, &cred, VFS_X);
    if (pr != OK) return pr;
    return fs_chdir(path);
}

/* ---------- 权限元数据系统调用 ---------- */

int vfs_chmod(const char *path, uint16_t mode) {
    ensure_loaded();
    struct resolved_path rp;
    int rr = resolve_path(path, &rp);
    if (rr != OK) return rr;

    int exists = path_exists(path);
    if (exists < 0) return exists;
    if (!exists) return ENOENT;

    struct vfs_cred cred;
    current_cred(&cred);
    struct vfs_inode *in = inode_get(rp.vol->name, rp.path);
    if (!in) return ENOMEM;

    if (cred.euid != VFS_UID_ROOT && cred.euid != in->uid) return EPERM;

    in->mode = (uint16_t)(mode & 07777);
    in->persisted = 1;
    return perm_save();
}

int vfs_chown(const char *path, int uid, int gid) {
    ensure_loaded();
    struct resolved_path rp;
    int rr = resolve_path(path, &rp);
    if (rr != OK) return rr;

    int exists = path_exists(path);
    if (exists < 0) return exists;
    if (!exists) return ENOENT;

    struct vfs_cred cred;
    current_cred(&cred);
    if (cred.euid != VFS_UID_ROOT) return EPERM;

    struct vfs_inode *in = inode_get(rp.vol->name, rp.path);
    if (!in) return ENOMEM;

    if (uid >= 0 && uid <= 0xFFFF) {
        if ((uint16_t)uid != in->uid) {
            in->uid = (uint16_t)uid;
            /* Unix 语义：换属主时清除 setuid/setgid 位 */
            in->mode &= (uint16_t)~(VFS_S_ISUID | VFS_S_ISGID);
        }
    }
    if (gid >= 0 && gid <= 0xFFFF) in->gid = (uint16_t)gid;
    in->persisted = 1;
    return perm_save();
}

int vfs_chgrp(const char *path, int gid) {
    ensure_loaded();
    if (gid < 0 || gid > 0xFFFF) return EINVAL;

    struct resolved_path rp;
    int rr = resolve_path(path, &rp);
    if (rr != OK) return rr;

    int exists = path_exists(path);
    if (exists < 0) return exists;
    if (!exists) return ENOENT;

    struct vfs_cred cred;
    current_cred(&cred);
    struct vfs_inode *in = inode_get(rp.vol->name, rp.path);
    if (!in) return ENOMEM;

    if (cred.euid != VFS_UID_ROOT) {
        if (cred.euid != in->uid) return EPERM;
        if (!cred_in_group(&cred, (uint16_t)gid)) return EPERM;
    }

    in->gid = (uint16_t)gid;
    in->persisted = 1;
    return perm_save();
}

int vfs_stat_path(const char *path, struct vfs_stat *out) {
    ensure_loaded();
    if (!out) return EINVAL;

    struct resolved_path rp;
    int rr = resolve_path(path, &rp);
    if (rr != OK) return rr;

    struct vfs_cred cred;
    current_cred(&cred);
    int tr = check_traverse(rp.vol->name, rp.path, &cred);
    if (tr != OK) return tr;

    int exists = path_exists(path);
    if (exists < 0) return exists;
    if (!exists) return ENOENT;

    struct vfs_inode *in = inode_get(rp.vol->name, rp.path);
    if (!in) return ENOMEM;

    memset(out, 0, sizeof(*out));
    out->ino = in->ino;
    out->uid = in->uid;
    out->gid = in->gid;
    out->mode = in->mode;

    fd_t fd = fs_open(path, FS_O_RDONLY);
    if (fd >= 0) {
        struct fstat_buf st;
        if (fs_fstat(fd, &st) == OK) out->size = st.size;
        fs_close(fd);
    }
    return OK;
}

int vfs_check_exec(const char *path, uint16_t *uid, uint16_t *gid,
                   uint16_t *mode) {
    ensure_loaded();
    struct resolved_path rp;
    int rr = resolve_path(path, &rp);
    if (rr != OK) return rr;

    int exists = path_exists(path);
    if (exists < 0) return exists;
    if (!exists) return ENOENT;

    struct vfs_cred cred;
    current_cred(&cred);
    struct vfs_inode *in = inode_get(rp.vol->name, rp.path);
    if (!in) return ENOMEM;

    int tr = check_traverse(rp.vol->name, rp.path, &cred);
    if (tr != OK) return tr;

    int pr = inode_perm(in, &cred, VFS_X);
    if (pr != OK) return pr;

    if (uid) *uid = in->uid;
    if (gid) *gid = in->gid;
    if (mode) *mode = in->mode;
    return OK;
}
