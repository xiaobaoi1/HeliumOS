#include "ime_dict.h"
#include "syscall.h"
#include "sys/mman.h"
#include "string.h"
#include "stdio.h"

/*
 * 词库二进制格式（小端）：
 *   0x00  char magic[8] = "IMEDICT\0"
 *   0x08  u32 version = 1
 *   0x0C  u32 record_count
 *   0x10  u32 sparse_count
 *   0x14  u32 sparse_off
 *   0x18  u32 records_off
 *   0x1C  u32 total_size
 *   0x20  u32 sparse_step
 *   0x24  u32 reserved
 * 稀疏索引：sparse_count 个 u32，记录区中每 sparse_step 条记录的首字节偏移，
 *           最后一个为记录区末尾偏移。
 * 记录：  u16 py_len | py[py_len] | u16 w_len | w[w_len] | u16 freq
 * 记录按 py 升序、同音按 freq 降序排列。
 */

#define IME_DICT_PATH "SYS:/SYSTEM/CONFIG/IME.DAT"

static const unsigned char *g_dict_base;
static int g_dict_loaded;
static int g_dict_failed;

static unsigned int rd16(const unsigned char *p) {
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8);
}

static unsigned int rd32(const unsigned char *p) {
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
           ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

static unsigned int rec_py_len(const unsigned char *r) { return rd16(r); }
static const char *rec_py(const unsigned char *r) { return (const char *)(r + 2); }
static unsigned int rec_w_len(const unsigned char *r) { return rd16(r + 2 + rec_py_len(r)); }
static const char *rec_w(const unsigned char *r) { return (const char *)(r + 4 + rec_py_len(r)); }
static unsigned int rec_size(const unsigned char *r) {
    return 6u + rec_py_len(r) + rec_w_len(r);
}

/* 比较记录中的拼音与目标拼音：<0 / 0 / >0 */
static int cmp_py(const unsigned char *r, const char *py, unsigned int py_len) {
    unsigned int rl = rec_py_len(r);
    const char *rp = rec_py(r);
    unsigned int n = rl < py_len ? rl : py_len;
    unsigned int i;
    for (i = 0; i < n; i++) {
        unsigned char a = (unsigned char)rp[i];
        unsigned char b = (unsigned char)py[i];
        if (a != b) return a < b ? -1 : 1;
    }
    if (rl == py_len) return 0;
    return rl < py_len ? -1 : 1;
}

/* 按需把词库映射进当前进程。词库约 12MB，不再嵌入 TERM/DESKTOP，
 * 避免每次打开终端都从 FAT32 读取并加载整块大文件。 */
static int dict_header_valid(const unsigned char *base, unsigned int size) {
    if (!base || size < 36) return 0;
    if (memcmp(base, "IMEDICT", 8) != 0) return 0;
    if (rd32(base + 8) != 1) return 0;              /* version */
    if (rd32(base + 12) == 0) return 0;             /* record_count */
    unsigned int total = rd32(base + 28);
    unsigned int sparse_off = rd32(base + 20);
    unsigned int sparse_count = rd32(base + 16);
    unsigned int rec_off = rd32(base + 24);
    if (total == 0 || total > size) return 0;
    if (rec_off < 36 || rec_off > total) return 0;
    if (sparse_count < 2 || sparse_off > total) return 0;
    if (sparse_off + sparse_count * 4 > total) return 0;
    return 1;
}

static const unsigned char *dict_base(void) {
    if (g_dict_loaded)
        return g_dict_base;
    if (g_dict_failed)
        return NULL;

    int fd = fs_open(IME_DICT_PATH, FS_O_RDONLY);
    if (fd < 0) {
        dprintf(2, "ime: cannot open %s (%d)\n", IME_DICT_PATH, fd);
        g_dict_failed = 1;
        return NULL;
    }

    struct fstat_buf st;
    if (fs_fstat(fd, &st) < 0 || st.size < 36) {
        dprintf(2, "ime: cannot stat %s\n", IME_DICT_PATH);
        fs_close(fd);
        g_dict_failed = 1;
        return NULL;
    }

    unsigned int addr = sys_mmap(0, st.size, PROT_READ,
                                 MAP_FILE, fd, 0);
    fs_close(fd);
    /* sys_mmap 失败时返回负错误码；不能只判断 -1。 */
    if ((int)addr <= 0) {
        dprintf(2, "ime: cannot map %s (%d bytes, %d)\n",
                IME_DICT_PATH, st.size, (int)addr);
        g_dict_failed = 1;
        return NULL;
    }

    const unsigned char *base = (const unsigned char*)addr;
    if (!dict_header_valid(base, st.size)) {
        dprintf(2, "ime: invalid dictionary header: %s\n", IME_DICT_PATH);
        sys_munmap(addr, st.size);
        g_dict_failed = 1;
        return NULL;
    }

    g_dict_base = base;
    g_dict_loaded = 1;
    dprintf(2, "ime: loaded %u records from %s\n",
            rd32(base + 12), IME_DICT_PATH);
    return g_dict_base;
}

unsigned int ime_dict_count(void) {
    const unsigned char *base = dict_base();
    return base ? rd32(base + 12) : 0;
}

/* 记录拼音是否以 prefix 开头 */
static int py_has_prefix(const unsigned char *r, const char *prefix,
                         unsigned int plen) {
    if (rec_py_len(r) < plen) return 0;
    return memcmp(rec_py(r), prefix, plen) == 0;
}

/* 定位第一个拼音 >= prefix 的记录偏移（利用稀疏索引二分）。 */
static unsigned int lower_bound_prefix(const unsigned char *base,
                                       unsigned int sparse_count,
                                       unsigned int sparse_off,
                                       unsigned int rec_off,
                                       unsigned int total,
                                       const char *prefix,
                                       unsigned int plen) {
    unsigned int lo = 0, hi = sparse_count - 2, off;
    while (lo < hi) {
        unsigned int mid = (lo + hi) / 2;
        const unsigned char *r = base + rd32(base + sparse_off + mid * 4);
        if (cmp_py(r, prefix, plen) < 0) lo = mid + 1;
        else hi = mid;
    }
    if (lo > 0) lo--;
    off = rd32(base + sparse_off + lo * 4);
    if (off < rec_off) off = rec_off;
    if (off > total) off = total;
    return off;
}

int ime_lookup_prefix(const char *prefix, struct ime_candidate *out,
                      int max, int skip) {
    const unsigned char *base = dict_base();
    unsigned int count, sparse_count, sparse_off, rec_off, total, plen, off;
    int cnt = 0;

    if (!prefix || !prefix[0] || !out || max <= 0 || !base) return 0;
    if (skip < 0) skip = 0;

    count = rd32(base + 12);
    sparse_count = rd32(base + 16);
    sparse_off = rd32(base + 20);
    rec_off = rd32(base + 24);
    total = rd32(base + 28);
    (void)count;
    if (sparse_count < 2 || rec_off > total) return 0;

    plen = (unsigned int)strlen(prefix);
    off = lower_bound_prefix(base, sparse_count, sparse_off, rec_off,
                             total, prefix, plen);

    while (off < total) {
        const unsigned char *r = base + off;
        /* 块起点可能早于目标前缀：跳过更小的记录。 */
        if (cmp_py(r, prefix, plen) < 0) {
            off += rec_size(r);
            continue;
        }
        if (!py_has_prefix(r, prefix, plen)) break;
        if (skip > 0) {
            skip--;
            off += rec_size(r);
            continue;
        }
        if (cnt >= max) break;
        out[cnt].pinyin = rec_py(r);
        out[cnt].pinyin_len = rec_py_len(r);
        out[cnt].word = rec_w(r);
        out[cnt].word_len = rec_w_len(r);
        cnt++;
        off += rec_size(r);
    }
    return cnt;
}

int ime_lookup_pinyin(const char *py, char *out, unsigned int outsz, int max) {
    const unsigned char *base = dict_base();
    unsigned int count, sparse_count, sparse_off, rec_off, total, step;
    unsigned int py_len, lo, hi, off, pos = 0;
    int cnt = 0;

    if (!py || !py[0] || !out || outsz == 0 || max <= 0 || !base) return 0;

    count = rd32(base + 12);
    sparse_count = rd32(base + 16);
    sparse_off = rd32(base + 20);
    rec_off = rd32(base + 24);
    total = rd32(base + 28);
    step = rd32(base + 32);
    (void)step;
    if (count == 0 || sparse_count < 2 || rec_off > total) return 0;

    py_len = (unsigned int)strlen(py);

    /* 先在稀疏索引上二分，定位目标可能所在的记录块。
     * sparse[0..sparse_count-2] 为记录起始偏移，最后一个元素为记录区末尾。
     * 用 lower_bound 找到第一个起始拼音 >= py 的块，再回退一块，
     * 以免同音词组跨越块边界时漏掉前半部分。 */
    lo = 0;
    hi = sparse_count - 2;
    while (lo < hi) {
        unsigned int mid = (lo + hi) / 2;
        const unsigned char *r = base + rd32(base + sparse_off + mid * 4);
        if (cmp_py(r, py, py_len) < 0) lo = mid + 1;
        else hi = mid;
    }
    if (lo > 0) lo--;

    off = rd32(base + sparse_off + lo * 4);
    if (off < rec_off) off = rec_off;

    /* 顺序扫描该块及其后的同音记录 */
    while (off < total && cnt < max) {
        const unsigned char *r = base + off;
        int c = cmp_py(r, py, py_len);
        if (c < 0) { off += rec_size(r); continue; }
        if (c > 0) break;
        {
            unsigned int wl = rec_w_len(r);
            if (pos + wl + 1 > outsz) break;
            memcpy(out + pos, rec_w(r), wl);
            pos += wl;
            out[pos++] = '\0';
            cnt++;
        }
        off += rec_size(r);
    }
    if (pos < outsz) out[pos] = '\0';   /* 末尾补充 NUL，便于按 '\0' 遍历 */
    return cnt;
}
