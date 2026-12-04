#include <random.h>
#include <stdint.h>
#include <string.h>
#include <printf.h>
#include <rtc.h>

/*
 * ChaCha20 作为 DRBG 核心：
 *   state[0..3]   = "expand 32-byte k"
 *   state[4..11]  = 256 位密钥（由 TSC / RTC / RDRAND / 中断抖动混合而来）
 *   state[12]     = 块计数器
 *   state[13..15] = nonce（固定 0，密钥每次请求都会重新混合）
 */
static uint32_t chacha_state[16];
static uint64_t pool_state;
static int have_rdrand;
static uint32_t mix_count;

#define ROTL32(x, n) (((x) << (n)) | ((x) >> (32 - (n))))

#define QR(a, b, c, d)          \
    do {                        \
        a += b; d ^= a; d = ROTL32(d, 16); \
        c += d; b ^= c; b = ROTL32(b, 12); \
        a += b; d ^= a; d = ROTL32(d, 8);  \
        c += d; b ^= c; b = ROTL32(b, 7);  \
    } while (0)

static inline uint64_t rdtsc64(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/* CPUID.01H:ECX.RDRAND[bit 30] */
static int cpu_has_rdrand(void) {
    uint32_t a = 1, b = 0, c = 0, d = 0;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
    return (int)((c >> 30) & 1u);
}

/* 直接编码 rdrand eax，避免依赖汇编器版本。 */
static int rdrand32(uint32_t *out) {
    unsigned char ok = 0;
    __asm__ volatile(".byte 0x0f, 0xc7, 0xf0; setc %1"
                     : "=a"(*out), "=qm"(ok));
    return ok ? 0 : -1;
}

static void chacha_block(const uint32_t in[16], uint8_t out[64]) {
    uint32_t x[16];
    for (int i = 0; i < 16; i++) x[i] = in[i];

    for (int i = 0; i < 10; i++) {
        QR(x[0], x[4], x[8],  x[12]);
        QR(x[1], x[5], x[9],  x[13]);
        QR(x[2], x[6], x[10], x[14]);
        QR(x[3], x[7], x[11], x[15]);
        QR(x[0], x[5], x[10], x[15]);
        QR(x[1], x[6], x[11], x[12]);
        QR(x[2], x[7], x[8],  x[13]);
        QR(x[3], x[4], x[9],  x[14]);
    }

    for (int i = 0; i < 16; i++) {
        uint32_t v = x[i] + in[i];
        out[i * 4 + 0] = (uint8_t)(v);
        out[i * 4 + 1] = (uint8_t)(v >> 8);
        out[i * 4 + 2] = (uint8_t)(v >> 16);
        out[i * 4 + 3] = (uint8_t)(v >> 24);
    }
    memset(x, 0, sizeof(x));
}

void random_mix(uint64_t sample) {
    /* splitmix64 风格混合，双射且开销低，可在 IRQ 中调用。 */
    pool_state ^= sample + 0x9E3779B97F4A7C15ull +
                  (pool_state << 6) + (pool_state >> 2);
    pool_state ^= pool_state >> 30;
    pool_state *= 0xBF58476D1CE4E5B9ull;
    pool_state ^= pool_state >> 27;
    mix_count++;

    /* 把池状态折入 ChaCha 密钥，下一次输出即包含新熵。 */
    chacha_state[4] ^= (uint32_t)pool_state;
    chacha_state[5] ^= (uint32_t)(pool_state >> 32);
}

void random_init(void) {
    static const uint32_t sigma[4] = {
        0x61707865u, 0x3320646eu, 0x79622d32u, 0x6b206574u
    };
    struct rtc_time now;
    uint64_t seed;
    uint32_t stack_marker = 0;

    memcpy(chacha_state, sigma, sizeof(sigma));
    memset(&now, 0, sizeof(now));
    rtc_read(&now);

    seed = rdtsc64();
    seed ^= ((uint64_t)(uintptr_t)&stack_marker << 17);
    seed ^= ((uint64_t)now.year << 48) | ((uint64_t)now.month << 40) |
            ((uint64_t)now.day << 32) | ((uint64_t)now.hour << 24) |
            ((uint64_t)now.minute << 16) | ((uint64_t)now.second << 8);

    have_rdrand = cpu_has_rdrand();
    if (have_rdrand) {
        for (int i = 0; i < 8; i++) {
            uint32_t r;
            if (rdrand32(&r) == 0) seed = (seed << 13) ^ (seed >> 7) ^ r;
        }
    }

    for (int i = 0; i < 8; i++) {
        seed += 0x9E3779B97F4A7C15ull;
        uint64_t z = seed;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        chacha_state[4 + i] = (uint32_t)(z ^ (z >> 31));
    }

    chacha_state[12] = 0;
    chacha_state[13] = 0;
    chacha_state[14] = 0;
    chacha_state[15] = 0;
    pool_state = seed ^ 0x243F6A8885A308D3ull;
    random_mix(rdtsc64());

    kprintf("[RAND] CSPRNG ready (rdrand=%d)\n", have_rdrand);
}

int random_bytes(void *out, uint32_t n) {
    uint8_t *p = (uint8_t *)out;
    if (!out) return -1;

    /* 每次请求重新吸收时间与硬件熵，块计数器继续递增。 */
    random_mix(rdtsc64());
    if (have_rdrand) {
        uint32_t r1, r2;
        if (rdrand32(&r1) == 0) random_mix(((uint64_t)r1 << 32) | r1);
        if (rdrand32(&r2) == 0) random_mix(r2);
    }

    while (n) {
        uint8_t block[64];
        chacha_state[12] += 1;
        chacha_block(chacha_state, block);
        uint32_t take = n < sizeof(block) ? n : sizeof(block);
        memcpy(p, block, take);
        p += take;
        n -= take;
        memset(block, 0, sizeof(block));
    }
    return 0;
}
