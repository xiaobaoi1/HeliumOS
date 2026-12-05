#include "syscall.h"
#include "stdio.h"
#include "string.h"
#include "errno.h"
#include "auth_proto.h"
#include <stdint.h>
#include <stddef.h>

/*
 * AUTH —— HeliumOS 认证服务（LSA 雏形）
 *
 * 由 init 在启动时以 root + CAP_AUTH_SERVICE 拉起，独占账户数据库
 * SYS:/SYSTEM/CONFIG/USER.DAT 与完整性密钥
 * SYS:/SYSTEM/CONFIG/USER.KEY 的读写。普通进程（包括
 * 登录界面 LOGON）只能通过匿名管道句柄提交用户名/密码，无法接触
 * 账户库；校验通过后由内核签发登录令牌，进程凭证从令牌派生。
 */

#define CREDENTIAL_PATH "SYS:/SYSTEM/CONFIG/USER.DAT"
#define KEY_PATH        "SYS:/SYSTEM/CONFIG/USER.KEY"

#define DB_MAGIC   0x43434148u   /* "HACC" 账户表 */
#define DB_VERSION 3u
#define DB_MAX_ACCOUNTS 16
#define DB_HEADER_SIZE  48
#define DB_RECORD_SIZE  132
#define DB_HMAC_OFFSET  16
#define DB_MAC_OFFSET   100

#define PASSWORD_MIN    8
#define HASH_ITERATIONS 12000
#define KEY_SIZE        32
#define LOCK_THRESHOLD  8
#define MAX_FAIL_COUNT  1000

#define FIRST_UID 1000

struct db_header {
    uint32_t magic;
    uint32_t version;
    uint32_t count;
    uint32_t reserved;
    uint8_t  hmac[32];       /* HMAC-SHA256(USER.KEY, 前 16 字节) */
};

struct db_account {
    uint16_t uid;
    uint16_t gid;
    uint8_t  username_len;
    uint8_t  flags;
    uint16_t reserved;
    uint8_t  salt[16];
    uint8_t  verifier[32];
    char     username[AUTH_NAME_MAX + 1];
    uint32_t fail_count;
    uint32_t lock_until;
    uint32_t reserved2;
    uint8_t  mac[32];        /* HMAC-SHA256(USER.KEY, 前 100 字节) */
};

/* 账户表 + 两个索引：
 *   - accounts[] 始终按 uid 升序保存，uid 索引即数组下标（二分查找）；
 *   - name_index[] 保存按用户名排序的槽位号（二分查找用户名）。
 */
static struct db_account g_accounts[DB_MAX_ACCOUNTS];
static uint16_t g_name_index[DB_MAX_ACCOUNTS];
static uint32_t g_count;
static int g_db_present;
static int g_db_broken;

/* ---------- SHA-256 / HMAC / PBKDF2 ---------- */

struct sha256_state {
    uint32_t h[8];
    uint64_t bits;
    uint8_t block[64];
    uint32_t used;
};

static const uint32_t sha256_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5,
    0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
    0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
    0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5,
    0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

static uint32_t rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32 - n));
}

static void sha256_transform(struct sha256_state *s, const uint8_t block[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[i * 4] << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) |
               (uint32_t)block[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t a = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^
                       (w[i - 15] >> 3);
        uint32_t b = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^
                       (w[i - 2] >> 10);
        w[i] = w[i - 16] + a + w[i - 7] + b;
    }

    uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3];
    uint32_t e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + s1 + ch + sha256_k[i] + w[i];
        uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = s0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d;
    s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

static void sha256_init(struct sha256_state *s) {
    static const uint32_t initial[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
    };
    memcpy(s->h, initial, sizeof(initial));
    s->bits = 0;
    s->used = 0;
}

static void sha256_update(struct sha256_state *s, const uint8_t *data,
                          uint32_t len) {
    while (len) {
        uint32_t take = 64 - s->used;
        if (take > len) take = len;
        memcpy(s->block + s->used, data, take);
        s->used += take;
        s->bits += (uint64_t)take * 8;
        data += take;
        len -= take;
        if (s->used == 64) {
            sha256_transform(s, s->block);
            s->used = 0;
        }
    }
}

static void sha256_final(struct sha256_state *s, uint8_t out[32]) {
    uint64_t bits = s->bits;
    s->block[s->used++] = 0x80;
    if (s->used > 56) {
        memset(s->block + s->used, 0, 64 - s->used);
        sha256_transform(s, s->block);
        s->used = 0;
    }
    memset(s->block + s->used, 0, 56 - s->used);
    for (int i = 0; i < 8; i++)
        s->block[63 - i] = (uint8_t)(bits >> (i * 8));
    sha256_transform(s, s->block);
    for (int i = 0; i < 8; i++) {
        out[i * 4] = (uint8_t)(s->h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(s->h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(s->h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)s->h[i];
    }
}

static void hmac_sha256(const uint8_t *key, uint32_t key_len,
                        const uint8_t *data, uint32_t data_len,
                        uint8_t out[32]) {
    uint8_t key_block[64] = {0};
    uint8_t inner[32];
    struct sha256_state s;

    if (key_len > sizeof(key_block)) {
        sha256_init(&s);
        sha256_update(&s, key, key_len);
        sha256_final(&s, key_block);
    } else {
        memcpy(key_block, key, key_len);
    }
    for (int i = 0; i < 64; i++) key_block[i] ^= 0x36;
    sha256_init(&s);
    sha256_update(&s, key_block, sizeof(key_block));
    sha256_update(&s, data, data_len);
    sha256_final(&s, inner);

    for (int i = 0; i < 64; i++) key_block[i] ^= (0x36 ^ 0x5c);
    sha256_init(&s);
    sha256_update(&s, key_block, sizeof(key_block));
    sha256_update(&s, inner, sizeof(inner));
    sha256_final(&s, out);
    memset(key_block, 0, sizeof(key_block));
    memset(inner, 0, sizeof(inner));
}

static void pbkdf2_sha256(const char *password, const uint8_t salt[16],
                          uint8_t out[32]) {
    uint8_t input[20], u[32], result[32];
    uint32_t pass_len = (uint32_t)strlen(password);
    memcpy(input, salt, 16);
    input[16] = 0; input[17] = 0; input[18] = 0; input[19] = 1;
    hmac_sha256((const uint8_t*)password, pass_len, input, sizeof(input), u);
    memcpy(result, u, sizeof(result));
    for (uint32_t i = 1; i < HASH_ITERATIONS; i++) {
        hmac_sha256((const uint8_t*)password, pass_len, u, sizeof(u), u);
        for (int j = 0; j < 32; j++) result[j] ^= u[j];
    }
    memcpy(out, result, sizeof(result));
    memset(input, 0, sizeof(input));
    memset(u, 0, sizeof(u));
    memset(result, 0, sizeof(result));
}

static void wipe(void *ptr, uint32_t size) {
    volatile uint8_t *p = (volatile uint8_t*)ptr;
    while (size--) *p++ = 0;
}

static int ct_equal(const uint8_t *a, const uint8_t *b, uint32_t n) {
    uint8_t diff = 0;
    for (uint32_t i = 0; i < n; i++) diff |= (uint8_t)(a[i] ^ b[i]);
    return diff == 0;
}

/* ---------- 文件工具 ---------- */

static int read_full_file(int fd, void *buf, uint32_t n) {
    uint8_t *p = (uint8_t*)buf;
    uint32_t got = 0;
    while (got < n) {
        int r = fs_read(fd, p + got, n - got);
        if (r <= 0) return -1;
        got += (uint32_t)r;
    }
    return 0;
}

static int write_full_file(int fd, const void *buf, uint32_t n) {
    const uint8_t *p = (const uint8_t*)buf;
    uint32_t sent = 0;
    while (sent < n) {
        int r = fs_write(fd, p + sent, n - sent);
        if (r <= 0) return -1;
        sent += (uint32_t)r;
    }
    return 0;
}

static int secure_random(void *out, uint32_t n) {
    int r = sys_getrandom(out, n);
    if (r == (int)n) return 0;
    return -1;
}

static int load_key(uint8_t key[KEY_SIZE]) {
    int fd = fs_open(KEY_PATH, FS_O_RDONLY);
    if (fd < 0) return -1;
    struct fstat_buf st;
    if (fs_fstat(fd, &st) < 0 || st.size != KEY_SIZE) {
        fs_close(fd);
        return -1;
    }
    int rc = read_full_file(fd, key, KEY_SIZE);
    fs_close(fd);
    return rc;
}

static int create_key(void) {
    uint8_t key[KEY_SIZE];
    if (secure_random(key, sizeof(key)) < 0) return -1;
    int fd = fs_open(KEY_PATH, FS_O_WRONLY | FS_O_CREAT | FS_O_TRUNC);
    if (fd < 0) { wipe(key, sizeof(key)); return -1; }
    int rc = write_full_file(fd, key, sizeof(key));
    fs_close(fd);
    wipe(key, sizeof(key));
    return rc;
}

static int load_or_create_key(uint8_t key[KEY_SIZE]) {
    if (load_key(key) == 0) return 0;
    if (create_key() < 0) return -1;
    return load_key(key);
}

static void account_mac(const struct db_account *acc, const uint8_t key[KEY_SIZE],
                        uint8_t out[32]) {
    hmac_sha256(key, KEY_SIZE, (const uint8_t*)acc, DB_MAC_OFFSET, out);
}

static void header_mac(const struct db_header *hdr, const uint8_t key[KEY_SIZE],
                       uint8_t out[32]) {
    hmac_sha256(key, KEY_SIZE, (const uint8_t*)hdr, DB_HMAC_OFFSET, out);
}

/* ---------- 索引 ---------- */

static int username_cmp(const char *a, const char *b) {
    return strcmp(a, b);
}

static void rebuild_name_index(void) {
    for (uint32_t i = 0; i < g_count; i++) g_name_index[i] = (uint16_t)i;
    /* 插入排序：账户数量很小，且索引只在加载/新增时重建。 */
    for (uint32_t i = 1; i < g_count; i++) {
        uint16_t v = g_name_index[i];
        int j = (int)i - 1;
        while (j >= 0 &&
               username_cmp(g_accounts[g_name_index[j]].username,
                            g_accounts[v].username) > 0) {
            g_name_index[j + 1] = g_name_index[j];
            j--;
        }
        g_name_index[j + 1] = v;
    }
}

/* 按 uid 二分查找（accounts 按 uid 升序）。 */
static int find_by_uid(uint16_t uid) {
    int lo = 0, hi = (int)g_count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        uint16_t v = g_accounts[mid].uid;
        if (v == uid) return mid;
        if (v < uid) lo = mid + 1;
        else hi = mid - 1;
    }
    return -1;
}

/* 按用户名二分查找（name_index 按用户名排序）。 */
static int find_by_name(const char *name) {
    int lo = 0, hi = (int)g_count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        int c = strcmp(g_accounts[g_name_index[mid]].username, name);
        if (c == 0) return g_name_index[mid];
        if (c < 0) lo = mid + 1;
        else hi = mid - 1;
    }
    return -1;
}

/* ---------- 账户库 ---------- */

/* 返回：0 成功（g_count 可能为 0），-1 损坏/不可用，1 尚未创建。 */
static int load_db(void) {
    g_count = 0;
    g_db_present = 0;
    g_db_broken = 0;

    int fd = fs_open(CREDENTIAL_PATH, FS_O_RDONLY);
    if (fd == ENOENT) return 1;
    if (fd < 0) { g_db_broken = 1; return -1; }

    struct fstat_buf st;
    if (fs_fstat(fd, &st) < 0 || st.size < DB_HEADER_SIZE) {
        fs_close(fd);
        g_db_broken = 1;
        return -1;
    }

    struct db_header hdr;
    if (read_full_file(fd, &hdr, sizeof(hdr)) < 0 ||
        hdr.magic != DB_MAGIC || hdr.version != DB_VERSION ||
        hdr.reserved != 0 || hdr.count > DB_MAX_ACCOUNTS ||
        st.size != DB_HEADER_SIZE + hdr.count * DB_RECORD_SIZE) {
        fs_close(fd);
        g_db_broken = 1;
        return -1;
    }

    uint8_t key[KEY_SIZE];
    if (load_key(key) < 0) {
        fs_close(fd);
        g_db_broken = 1;
        return -1;
    }

    uint8_t mac[32];
    header_mac(&hdr, key, mac);
    if (!ct_equal(mac, hdr.hmac, 32)) {
        wipe(key, sizeof(key));
        fs_close(fd);
        g_db_broken = 1;
        return -1;
    }

    for (uint32_t i = 0; i < hdr.count; i++) {
        struct db_account acc;
        if (read_full_file(fd, &acc, sizeof(acc)) < 0) {
            wipe(key, sizeof(key));
            fs_close(fd);
            g_db_broken = 1;
            g_count = 0;
            return -1;
        }
        account_mac(&acc, key, mac);
        if (!ct_equal(mac, acc.mac, 32) ||
            acc.username_len == 0 || acc.username_len > AUTH_NAME_MAX ||
            acc.username[acc.username_len] != '\0' ||
            acc.fail_count > MAX_FAIL_COUNT ||
            (i > 0 && acc.uid <= g_accounts[i - 1].uid)) {
            /* 记录被篡改或未按 uid 排序：整体拒绝，绝不重建。 */
            wipe(key, sizeof(key));
            fs_close(fd);
            g_db_broken = 1;
            g_count = 0;
            return -1;
        }
        for (uint32_t j = acc.username_len + 1;
             j < sizeof(acc.username); j++) {
            if (acc.username[j] != '\0') {
                wipe(key, sizeof(key));
                fs_close(fd);
                g_db_broken = 1;
                g_count = 0;
                return -1;
            }
        }
        if (find_by_name(acc.username) >= 0) {
            wipe(key, sizeof(key));
            fs_close(fd);
            g_db_broken = 1;
            g_count = 0;
            return -1;
        }
        g_accounts[g_count] = acc;
        /* find_by_name 依赖索引，逐条加入时临时线性检查。 */
        for (uint32_t k = 0; k < g_count; k++) {
            if (strcmp(g_accounts[k].username, acc.username) == 0) {
                wipe(key, sizeof(key));
                fs_close(fd);
                g_db_broken = 1;
                g_count = 0;
                return -1;
            }
        }
        g_count++;
        rebuild_name_index();
    }
    fs_close(fd);
    wipe(key, sizeof(key));
    g_db_present = 1;
    return 0;
}

static int save_db(void) {
    uint8_t key[KEY_SIZE];
    if (g_count > 0) {
        if (load_or_create_key(key) < 0) return -1;
    } else if (load_key(key) < 0) {
        if (create_key() < 0) return -1;
        if (load_key(key) < 0) return -1;
    }

    struct db_header hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = DB_MAGIC;
    hdr.version = DB_VERSION;
    hdr.count = g_count;
    header_mac(&hdr, key, hdr.hmac);

    for (uint32_t i = 0; i < g_count; i++)
        account_mac(&g_accounts[i], key, g_accounts[i].mac);

    int fd = fs_open(CREDENTIAL_PATH, FS_O_WRONLY | FS_O_CREAT | FS_O_TRUNC);
    if (fd < 0) { wipe(key, sizeof(key)); return -1; }

    int rc = 0;
    if (write_full_file(fd, &hdr, sizeof(hdr)) < 0) rc = -1;
    for (uint32_t i = 0; rc == 0 && i < g_count; i++) {
        if (write_full_file(fd, &g_accounts[i], sizeof(g_accounts[i])) < 0)
            rc = -1;
    }
    fs_close(fd);
    wipe(key, sizeof(key));

    /* 账户库与密钥只有 AUTH（root）可读写。 */
    vfs_chmod(CREDENTIAL_PATH, 0600);
    vfs_chmod(KEY_PATH, 0600);
    g_db_present = 1;
    return rc;
}

/* ---------- 账户操作 ---------- */

/* 固定长度缓冲区的有界字符串长度，避免未终止的协议字段越界读。 */
static int bounded_len(const char *s, uint32_t max) {
    for (uint32_t i = 0; i <= max; i++) {
        if (s[i] == '\0') return (int)i;
    }
    return -1;
}

static int valid_username(const char *name, uint32_t len) {
    if (len == 0 || len > AUTH_NAME_MAX) return 0;
    for (uint32_t i = 0; i < len; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'))
            return 0;
    }
    return 1;
}

static int64_t days_from_civil(int y, int m, int d) {
    y -= (m <= 2);
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy =
        (153u * (unsigned)(m + (m > 2 ? -3 : 9)) + 2u) / 5u + (unsigned)d - 1u;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static uint32_t now_seconds(void) {
    struct rtc_time t;
    memset(&t, 0, sizeof(t));
    if (rtc_get_time(&t) < 0) return 0;
    if (t.year < 1970 || t.month < 1 || t.month > 12 ||
        t.day < 1 || t.day > 31)
        return 0;
    int64_t days = days_from_civil((int)t.year, t.month, t.day);
    if (days < 0) return 0;
    return (uint32_t)(days * 86400 + (uint32_t)t.hour * 3600 +
                      (uint32_t)t.minute * 60 + t.second);
}

/* 连续失败达到阈值后锁定：1min, 2min, 4min ... 64min（封顶） */
static uint32_t lock_seconds(uint32_t fails) {
    if (fails < LOCK_THRESHOLD) return 0;
    uint32_t shift = fails - LOCK_THRESHOLD;
    if (shift > 6) shift = 6;
    return 60u << shift;
}

static int ensure_directory(const char *path) {
    int dd = fs_opendir(path);
    if (dd >= 0) {
        fs_closedir(dd);
        return 0;
    }
    if (fs_mkdir(path) >= 0) return 0;
    dd = fs_opendir(path);
    if (dd >= 0) {
        fs_closedir(dd);
        return 0;
    }
    return -1;
}

static void own_user_dir(const char *path, uint16_t uid, uint16_t gid) {
    vfs_chown(path, uid, gid);
    vfs_chmod(path, 0700);
}

static int ensure_user_profile(const char *username, uint16_t uid,
                               uint16_t gid) {
    static const char *const folders[] = {
        "desktop", "downloads", "photos", "documents", "music"
    };
    char path[128];
    if (ensure_directory("SYS:/USERS") < 0) return -1;
    int n = snprintf(path, sizeof(path), "SYS:/USERS/%s", username);
    if (n < 0 || n >= (int)sizeof(path) || ensure_directory(path) < 0)
        return -1;
    own_user_dir(path, uid, gid);

    char home[128];
    memcpy(home, path, strlen(path) + 1);
    for (unsigned i = 0; i < sizeof(folders) / sizeof(folders[0]); i++) {
        n = snprintf(path, sizeof(path), "%s/%s", home, folders[i]);
        if (n < 0 || n >= (int)sizeof(path) || ensure_directory(path) < 0)
            return -1;
        own_user_dir(path, uid, gid);
    }
    return 0;
}

/* 创建账户：仅当账户库为空（首次启动）或请求者是 root 时允许。 */
static uint32_t handle_create(const struct auth_request *req,
                              struct auth_reply *rep) {
    if (g_db_broken) return AUTH_ST_ERROR;
    int name_len = bounded_len(req->username, AUTH_NAME_MAX);
    int pass_len = bounded_len(req->password, AUTH_PASS_MAX);
    if (name_len < 0 || pass_len < 0) return AUTH_ST_ERROR;
    if (!valid_username(req->username, (uint32_t)name_len))
        return AUTH_ST_ERROR;
    if (pass_len < PASSWORD_MIN) return AUTH_ST_ERROR;
    if (find_by_name(req->username) >= 0) return AUTH_ST_EXISTS;

    if (g_count > 0) {
        struct proc_info info;
        memset(&info, 0, sizeof(info));
        if (proc_query(req->pid, &info) < 0 || info.euid != 0)
            return AUTH_ST_ERROR;
    }

    if (g_count >= DB_MAX_ACCOUNTS) return AUTH_ST_ERROR;

    uint16_t uid = FIRST_UID;
    if (g_count > 0) {
        uint32_t next = (uint32_t)g_accounts[g_count - 1].uid + 1;
        if (next > 0xFFFFu) return AUTH_ST_ERROR;
        uid = (uint16_t)next;
    }

    struct db_account *acc = &g_accounts[g_count];
    memset(acc, 0, sizeof(*acc));
    acc->uid = uid;
    acc->gid = uid;
    acc->username_len = (uint8_t)strlen(req->username);
    memcpy(acc->username, req->username, acc->username_len + 1);
    if (secure_random(acc->salt, sizeof(acc->salt)) < 0)
        return AUTH_ST_ERROR;
    pbkdf2_sha256(req->password, acc->salt, acc->verifier);

    g_count++;
    rebuild_name_index();
    if (save_db() < 0) {
        g_count--;
        rebuild_name_index();
        return AUTH_ST_ERROR;
    }
    if (ensure_user_profile(acc->username, acc->uid, acc->gid) < 0)
        dprintf(2, "auth: warning: user profile setup failed for %s\n",
                acc->username);

    rep->uid = acc->uid;
    rep->gid = acc->gid;
    return AUTH_ST_OK;
}

static uint32_t handle_check(const struct auth_request *req,
                             struct auth_reply *rep) {
    if (g_db_broken) return AUTH_ST_ERROR;

    int idx = find_by_name(req->username);
    if (idx < 0) return AUTH_ST_FAIL;

    struct db_account *acc = &g_accounts[idx];
    uint32_t now = now_seconds();
    if (now && acc->lock_until && acc->lock_until > now) {
        rep->fail_count = acc->fail_count;
        rep->lock_seconds = acc->lock_until - now;
        return AUTH_ST_LOCKED;
    }

    uint8_t candidate[32];
    pbkdf2_sha256(req->password, acc->salt, candidate);
    int ok = ct_equal(candidate, acc->verifier, 32) &&
             strcmp(req->username, acc->username) == 0;
    wipe(candidate, sizeof(candidate));

    if (ok) {
        if (acc->fail_count || acc->lock_until) {
            acc->fail_count = 0;
            acc->lock_until = 0;
            if (save_db() < 0)
                dprintf(2, "auth: warning: could not persist login success\n");
        }
        /* 账户可能由离线工具导入，或用户目录被删除；登录时补齐并
         * 校正属主/权限（幂等）。 */
        if (ensure_user_profile(acc->username, acc->uid, acc->gid) < 0)
            dprintf(2, "auth: warning: profile setup failed for %s\n",
                    acc->username);

        /* 令牌由内核对象承载；AUTH 只把它授予请求进程（LOGON）。 */
        uint16_t groups[1] = { acc->gid };
        int th = sys_auth_issue(acc->uid, acc->gid, groups, 1);
        if (th < 0) return AUTH_ST_ERROR;
        int target_h = sys_token_grant(th, req->pid);
        sys_token_close(th);
        if (target_h < 0) return AUTH_ST_ERROR;

        rep->uid = acc->uid;
        rep->gid = acc->gid;
        rep->token_handle = target_h;
        return AUTH_ST_OK;
    }

    /* 失败：持久化计数、锁定。 */
    if (acc->fail_count < MAX_FAIL_COUNT) acc->fail_count++;
    uint32_t lock = lock_seconds(acc->fail_count);
    if (lock && now) acc->lock_until = now + lock;
    else if (acc->fail_count < LOCK_THRESHOLD) acc->lock_until = 0;
    if (save_db() < 0)
        dprintf(2, "auth: warning: could not persist failure count\n");

    rep->fail_count = acc->fail_count;
    if (lock) {
        rep->lock_seconds = lock;
        return AUTH_ST_LOCKED;
    }
    return AUTH_ST_FAIL;
}

static void handle_request(const struct auth_request *req,
                           struct auth_reply *rep) {
    memset(rep, 0, sizeof(*rep));
    rep->magic = AUTH_REP_MAGIC;
    rep->token_handle = -1;

    if (req->magic != AUTH_REQ_MAGIC) {
        rep->status = AUTH_ST_ERROR;
        return;
    }

    switch (req->type) {
        case AUTH_OP_STATUS:
            if (g_db_broken) rep->status = AUTH_ST_ERROR;
            else if (g_count == 0) rep->status = AUTH_ST_EMPTY;
            else rep->status = AUTH_ST_OK;
            break;
        case AUTH_OP_CHECK:
            rep->status = handle_check(req, rep);
            break;
        case AUTH_OP_CREATE:
            rep->status = handle_create(req, rep);
            break;
        default:
            rep->status = AUTH_ST_ERROR;
            break;
    }
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    int state = load_db();
    if (state < 0)
        dprintf(2, "auth: account database is corrupted; refusing service\n");

    for (;;) {
        struct auth_request req;
        int n = pipe_read(AUTH_REQ_HANDLE, &req, sizeof(req));
        if (n <= 0) {
            /* 所有写端暂时关闭（登录窗口重启中）或句柄异常：
             * 不要忙等，稍后重试。 */
            sys_sleep_ms(50);
            continue;
        }
        if (n != (int)sizeof(req)) continue;

        struct auth_reply rep;
        handle_request(&req, &rep);
        wipe(&req, sizeof(req));
        pipe_write(AUTH_REP_HANDLE, &rep, sizeof(rep));
    }
    return 0;
}
