#include "syscall.h"
#include "stdio.h"
#include "string.h"
#include <stdint.h>

#define CREDENTIAL_PATH "SYS:/USER.DAT"
#define CREDENTIAL_MAGIC 0x484C5553u
#define CREDENTIAL_VERSION 1u
#define USERNAME_MAX 31
#define PASSWORD_MIN 8
#define PASSWORD_MAX 64
#define HASH_ITERATIONS 12000

struct credential_record {
    uint32_t magic;
    uint16_t version;
    uint8_t username_len;
    uint8_t reserved;
    uint8_t salt[16];
    uint8_t verifier[32];
    char username[32];
};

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

static int write_all(const void *data, uint32_t size) {
    const uint8_t *p = (const uint8_t*)data;
    while (size) {
        int n = sys_write(STDOUT_FILENO, p, size);
        if (n <= 0) return -1;
        p += n;
        size -= (uint32_t)n;
    }
    return 0;
}

static int write_text(const char *text) {
    return write_all(text, (uint32_t)strlen(text));
}

static int read_line(const char *prompt, char *out, uint32_t capacity,
                     int mask) {
    uint32_t len = 0;
    int overflow = 0;
    if (write_all(prompt, (uint32_t)strlen(prompt)) < 0) return -1;
    for (;;) {
        char ch;
        int n = sys_read(STDIN_FILENO, &ch, 1);
        if (n != 1) return -1;
        if (ch == '\r' || ch == '\n') {
            write_all("\r\n", 2);
            if (overflow) {
                wipe(out, capacity);
                return -2;
            }
            out[len] = '\0';
            return (int)len;
        }
        if (overflow) continue;
        if (ch == '\b' || (unsigned char)ch == 0x7f) {
            if (len) {
                len--;
                out[len] = '\0';
                write_all("\b \b", 3);
            }
            continue;
        }
        if ((unsigned char)ch < 0x20 || (unsigned char)ch > 0x7e ||
            len + 1 >= capacity) {
            if (len + 1 >= capacity) overflow = 1;
            continue;
        }
        out[len++] = ch;
        out[len] = '\0';
        char echo = mask ? '*' : ch;
        write_all(&echo, 1);
    }
}

static int valid_username(const char *name, uint32_t len) {
    if (len == 0 || len > USERNAME_MAX) return 0;
    for (uint32_t i = 0; i < len; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'))
            return 0;
    }
    return 1;
}

static int read_credentials(struct credential_record *record) {
    int fd = fs_open(CREDENTIAL_PATH, FS_O_RDONLY);
    if (fd < 0) return 0;
    struct fstat_buf st;
    if (fs_fstat(fd, &st) < 0 || st.size != sizeof(*record)) {
        fs_close(fd);
        return -1;
    }
    uint8_t *p = (uint8_t*)record;
    uint32_t remaining = sizeof(*record);
    while (remaining) {
        int n = fs_read(fd, p, remaining);
        if (n <= 0) {
            fs_close(fd);
            return -1;
        }
        p += n;
        remaining -= (uint32_t)n;
    }
    fs_close(fd);
    if (record->magic != CREDENTIAL_MAGIC ||
        record->version != CREDENTIAL_VERSION || record->reserved != 0 ||
        record->username_len == 0 || record->username_len > USERNAME_MAX ||
        record->username[record->username_len] != '\0' ||
        !valid_username(record->username, record->username_len))
        return -1;
    for (uint32_t i = record->username_len + 1; i < sizeof(record->username); i++)
        if (record->username[i] != '\0') return -1;
    return 1;
}

static void make_salt(uint8_t salt[16], const char *username) {
    struct rtc_time now;
    uint8_t seed[32] = {0};
    uint32_t pid = (uint32_t)proc_getpid();
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    memset(&now, 0, sizeof(now));
    rtc_get_time(&now);
    memcpy(seed, &now, sizeof(now));
    memcpy(seed + 12, &lo, sizeof(lo));
    memcpy(seed + 16, &hi, sizeof(hi));
    memcpy(seed + 20, &pid, sizeof(pid));
    uint32_t n = (uint32_t)strlen(username);
    if (n > 8) n = 8;
    memcpy(seed + 24, username, n);
    struct sha256_state s;
    uint8_t digest[32];
    sha256_init(&s);
    sha256_update(&s, seed, sizeof(seed));
    sha256_final(&s, digest);
    memcpy(salt, digest, 16);
    wipe(seed, sizeof(seed));
    wipe(digest, sizeof(digest));
}

static int save_credentials(struct credential_record *record) {
    int fd = fs_open(CREDENTIAL_PATH,
                     FS_O_WRONLY | FS_O_CREAT | FS_O_TRUNC);
    if (fd < 0) return -1;
    const uint8_t *p = (const uint8_t*)record;
    uint32_t remaining = sizeof(*record);
    while (remaining) {
        int n = fs_write(fd, p, remaining);
        if (n <= 0) {
            fs_close(fd);
            fs_unlink(CREDENTIAL_PATH);
            return -1;
        }
        p += n;
        remaining -= (uint32_t)n;
    }
    fs_close(fd);
    return 0;
}

static int setup_account(struct credential_record *record) {
    char username[USERNAME_MAX + 1] = {0};
    char password[PASSWORD_MAX + 1] = {0};
    char confirm[PASSWORD_MAX + 1] = {0};

    for (;;) {
        int len = read_line("New username (letters, digits, . _ -): ",
                            username, sizeof(username), 0);
        if (len == -2) {
            write_text("Username is too long.\r\n");
            continue;
        }
        if (len < 0) goto failed;
        if (valid_username(username, (uint32_t)len)) break;
        write_text("Username must be 1-31 valid characters.\r\n");
    }
    for (;;) {
        int len = read_line("New password (8-64 characters): ",
                            password, sizeof(password), 1);
        if (len == -2) {
            write_text("Password is too long.\r\n");
            continue;
        }
        if (len < 0) goto failed;
        if (len >= PASSWORD_MIN) break;
        write_text("Password must contain at least 8 characters.\r\n");
        wipe(password, sizeof(password));
    }
    int confirm_len = read_line("Confirm password: ", confirm,
                                sizeof(confirm), 1);
    if (confirm_len < 0) goto failed;
    if (confirm_len == -2) {
        write_text("Confirmation is too long; restart setup.\r\n");
        goto failed;
    }
    if (strcmp(password, confirm) != 0) {
        write_text("Passwords did not match; restart setup.\r\n");
        goto failed;
    }

    memset(record, 0, sizeof(*record));
    record->magic = CREDENTIAL_MAGIC;
    record->version = CREDENTIAL_VERSION;
    record->username_len = (uint8_t)strlen(username);
    memcpy(record->username, username, record->username_len + 1);
    make_salt(record->salt, username);
    pbkdf2_sha256(password, record->salt, record->verifier);
    wipe(username, sizeof(username));
    wipe(password, sizeof(password));
    wipe(confirm, sizeof(confirm));
    if (save_credentials(record) < 0) {
        write_text("Could not save credentials to SYS storage.\r\n");
        return -1;
    }
    write_text("Account created. Sign in to continue.\r\n\r\n");
    return 0;

failed:
    wipe(username, sizeof(username));
    wipe(password, sizeof(password));
    wipe(confirm, sizeof(confirm));
    return -1;
}

static int authenticate(const struct credential_record *record) {
    char username[USERNAME_MAX + 1] = {0};
    char password[PASSWORD_MAX + 1] = {0};
    uint8_t candidate[32];

    for (;;) {
        int name_len = read_line("Username: ", username, sizeof(username), 0);
        if (name_len == -2) {
            write_text("Login failed. Try again.\r\n\r\n");
            continue;
        }
        if (name_len < 0) goto failed;
        int pass_len = read_line("Password: ", password, sizeof(password), 1);
        if (pass_len == -2) {
            write_text("Login failed. Try again.\r\n\r\n");
            wipe(username, sizeof(username));
            sys_sleep_ms(500);
            continue;
        }
        if (pass_len < 0) goto failed;

        pbkdf2_sha256(password, record->salt, candidate);
        uint8_t diff = (uint8_t)(name_len != record->username_len);
        for (int i = 0; i < 32; i++)
            diff |= candidate[i] ^ record->verifier[i];
        if (!diff && strcmp(username, record->username) == 0) {
            wipe(username, sizeof(username));
            wipe(password, sizeof(password));
            wipe(candidate, sizeof(candidate));
            return 0;
        }
        wipe(password, sizeof(password));
        wipe(candidate, sizeof(candidate));
        write_text("Login failed. Try again.\r\n\r\n");
        sys_sleep_ms(500);
    }

failed:
    wipe(username, sizeof(username));
    wipe(password, sizeof(password));
    wipe(candidate, sizeof(candidate));
    return -1;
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

static int ensure_user_profile(const char *username) {
    static const char *const folders[] = {
        "desktop", "downloads", "photos", "documents", "music"
    };
    char path[128];
    if (ensure_directory("SYS:/USERS") < 0) return -1;
    int n = snprintf(path, sizeof(path), "SYS:/USERS/%s", username);
    if (n < 0 || n >= (int)sizeof(path) || ensure_directory(path) < 0)
        return -1;

    char home[128];
    memcpy(home, path, strlen(path) + 1);
    for (int i = 0; i < (int)(sizeof(folders) / sizeof(folders[0])); i++) {
        n = snprintf(path, sizeof(path), "%s/%s", home, folders[i]);
        if (n < 0 || n >= (int)sizeof(path) || ensure_directory(path) < 0)
            return -1;
    }
    return 0;
}

int main(int argc, char **argv) {
    struct credential_record record;
    int success_fd = -1;

    if (term_set_raw(1) < 0) {
        dprintf(2, "logon: must be launched in a terminal window\n");
        return 1;
    }
    if (argc > 1 && argv[1] && argv[1][0])
        success_fd = pipe_open(argv[1], 1);

    write_text("\r\nHeliumOS account login\r\n"
               "-----------------------\r\n");
    int state = read_credentials(&record);
    if (state < 0) {
        write_text("Credential record is invalid; refusing login.\r\n");
        return 1;
    }
    if (state == 0) {
        write_text("First boot: create the local account.\r\n\r\n");
        if (setup_account(&record) < 0) return 1;
    }
    if (authenticate(&record) < 0) return 1;
    if (ensure_user_profile(record.username) < 0) {
        write_text("Could not create the user profile directories.\r\n");
        wipe(&record, sizeof(record));
        return 1;
    }

    write_text("Login successful.\r\n");
    if (success_fd >= 0) {
        struct {
            char token;
            char username[32];
        } success = { 'L', {0} };
        memcpy(success.username, record.username, sizeof(success.username));
        if (pipe_write(success_fd, &success, sizeof(success)) !=
            sizeof(success)) {
            write_text("Could not notify the system about login.\r\n");
            pipe_close(success_fd);
            wipe(&record, sizeof(record));
            return 1;
        }
        pipe_close(success_fd);
    }
    wipe(&record, sizeof(record));
    term_set_raw(0);
    return 0;
}
