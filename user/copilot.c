/* copilot.c —— HeliumOS 内置 AI Agent（Copilot）
 *
 * 默认通过 QEMU 用户态网络访问宿主机 llama-server（10.0.2.2:8080/8081，
 * OpenAI 兼容 /v1/chat/completions），可使用 Qwen2.5-Coder-7B / DeepSeek /
 * Gemma 等更大模型：
 *   - 模型自主决定是否调用工具（run_command/read_file/write_file/...），
 *     无需用户固定提示词或斜杠命令
 *   - Agent 循环：工具输出写回对话上下文后继续推理，支持多轮工具调用，
 *     且历史（含工具结果）跨用户提问保留
 *   - 宿主机服务不可用时自动回退到内置 SmolLM2-135M-Instruct 本地推理
 *     （纯整数定点 Q16.16，不依赖 FPU/SSE/libm，内置 KV 缓存）
 *   - WinUI 风格聊天窗口（MethylUI），从开始菜单 "Copilot" 启动
 *   - 手动命令：/help /run(!) /read /write /append /del /ls；Tools 开关可禁用
 *
 * 本地回退模型固定为 SmolLM2-135M-Instruct Q8_0：
 *   layers=30 embd=576 ffn=1536 heads=9 kv_heads=3 head_dim=64 vocab=49152
 * 文件放置：
 *   SYS:/SYSTEM/MODELS/COPILOT.GGUF
 *   SYS:/SYSTEM/MODELS/COPILOT.KV   (可选，系统提示预计算 KV)
 *
 * 也可以在 PC 上以 COPILOT_HOST 编译做离线验证/生成 KV：
 *   cl /DCOPILOT_HOST /O2 copilot.c
 *   copilot <model.gguf> ask "Who are you?"
 *   copilot <model.gguf> dumpkv copilot.kv
 */

#ifdef COPILOT_HOST
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#else
#include "methylui/mui.h"
#include "methylui/mui_theme.h"
#include "methylui/mui_draw.h"
#include "syscall.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "errno.h"
#include <stdint.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#endif

#ifndef COPILOT_HOST
/* 推理内核是纯整数密集循环；用户程序默认不带 -O，单独给本文件开 O2 */
#pragma GCC optimize("O2,unroll-loops")
#endif

/* ============================================================
 * 配置
 * ============================================================ */

#define CTX_MAX      256          /* KV 缓存位置数（提示 + 回答） */
#define MAX_GEN      112          /* 单次回答最多生成 token */
#define MAX_QUESTION 160          /* 用户问题最多字节 */

#define MODEL_PATH   "SYS:/SYSTEM/MODELS/COPILOT.GGUF"
#define KV_PATH      "SYS:/SYSTEM/MODELS/COPILOT.KV"

#define N_LAYERS     30
#define DIM          576
#define FFN_DIM      1536
#define N_HEADS      9
#define N_KV_HEADS   3
#define HEAD_DIM     64
#define KV_DIM       (N_KV_HEADS * HEAD_DIM)   /* 192 */
#define VOCAB        49152
#define MAX_TENSORS  320
#define HASH_SIZE    131072                    /* 词表/merges 哈希表桶数 */

/* 系统提示：包含 Agent 动作协议。
 * 注意：修改 SYS_PROMPT 后需用宿主模式重新生成 KV
 * （copilot <model.gguf> dumpkv copilot.kv），否则哈希不匹配会退回
 * 在线预计算系统提示（首字变慢，但功能不受影响）。 */
#define SYS_PROMPT \
    "You are Copilot, HeliumOS AI agent. Be helpful and concise.\n" \
    "Tool actions: RUN: cmd | READ: path | LIST: path | DELETE: path | WRITE: path + lines + END\n" \
    "User: Run ls\nAssistant: RUN: ls\n" \
    "User: Read SYS:/A.TXT\nAssistant: READ: SYS:/A.TXT\n" \
    "Otherwise answer briefly."

/* ============================================================
 * 整数定点数学（Q16.16），不使用浮点
 * ============================================================ */

static int32_t clamp_i64(int64_t v) {
    if (v > 2147483647LL) return 2147483647;
    if (v < -2147483647LL - 1) return -2147483647 - 1;
    return (int32_t)v;
}

static inline int32_t shift_round(int64_t v, int s) {
    if (s <= 0) return clamp_i64(v);
    if (s >= 64) return v < 0 ? -1 : 0;
    int64_t half = 1LL << (s - 1);
    if (v >= 0) v = (v + half) >> s;
    else        v = -(((-v) + half) >> s);
    return clamp_i64(v);
}

static inline int32_t mul_q16(int32_t a, int32_t b) {
    return shift_round((int64_t)a * (int64_t)b, 16);
}

static uint64_t isqrt64(uint64_t x) {
    uint64_t res = 0, bit = 1ULL << 62;
    while (bit > x) bit >>= 2;
    while (bit) {
        if (x >= res + bit) {
            x -= res + bit;
            res = (res >> 1) + bit;
        } else {
            res >>= 1;
        }
        bit >>= 2;
    }
    return res;
}

/* fp16 → Q32.32（只用于正权重 scale，值域 < 1；超出则饱和） */
static uint32_t fp16_scale_q32(uint16_t h) {
    unsigned sign = h >> 15;
    unsigned exp = (h >> 10) & 31;
    unsigned man = h & 1023;
    uint64_t val;
    if (sign) return 0;
    if (exp == 0) {
        if (!man) return 0;
        val = (uint64_t)man << 8;          /* man * 2^-24 * 2^32 */
    } else {
        uint64_t m = 1024u + man;
        int sh = (int)exp + 7;
        if (sh >= 64) return 0xFFFFFFFFu;
        val = m << sh;
    }
    if (val > 0xFFFFFFFFULL) return 0xFFFFFFFFu;
    return (uint32_t)val;
}

/* IEEE754 f32 → Q16.16 */
static int32_t f32_to_q16(uint32_t u) {
    unsigned sign = u >> 31;
    unsigned exp = (u >> 23) & 255;
    unsigned man = u & 0x7FFFFF;
    if (exp == 0) return 0;
    uint64_t m = 0x800000u | man;
    int sh = (int)exp - 134;
    uint64_t v;
    if (sh >= 0) {
        if (sh > 40) return sign ? (-2147483647 - 1) : 2147483647;
        v = m << sh;
    } else {
        int rs = -sh;
        if (rs >= 64) v = 0;
        else v = (m + (1ULL << (rs - 1))) >> rs;
    }
    int64_t sv = sign ? -(int64_t)v : (int64_t)v;
    return clamp_i64(sv);
}

/* exp(-t)，t 为 Q16.16 非负实数 */
static int32_t exp_neg_q16(int32_t t) {
    if (t <= 0) return 65536;
    if (t >= 20 * 65536) return 0;
    const int32_t LN2 = 45426;             /* 0.693147 * 65536 */
    int n = t / LN2;
    if (n > 20) return 0;
    int32_t r = t - n * LN2;
    int32_t r2 = mul_q16(r, r);
    int32_t r3 = mul_q16(r2, r);
    int32_t r4 = mul_q16(r3, r);
    int32_t r5 = mul_q16(r4, r);
    int32_t y = 65536 - r + mul_q16(r2, 32768) - mul_q16(r3, 10923)
              + mul_q16(r4, 2731) - mul_q16(r5, 546);
    if (y < 0) y = 0;
    if (n > 0) y >>= n;
    return y;
}

/* silu(x) = x * sigmoid(x)，x 为 Q16.16 */
static int32_t silu_q16(int32_t x) {
    int32_t ax = x < 0 ? -x : x;
    int32_t e = exp_neg_q16(ax);
    uint32_t denom = 65536u + (uint32_t)e;
    uint32_t inv = 0xFFFFFFFFu / denom;    /* ≈ 65536 / (1 + e) */
    int32_t sig = (x >= 0) ? (int32_t)inv : (int32_t)(65536u - inv);
    return mul_q16(x, sig);
}

/* ============================================================
 * GPT-2 字节 → Unicode 映射（词表 token 字符串是映射后的 UTF-8）
 * ============================================================ */

static int16_t g_cp2byte[512];

static void gpt2_map_init(void) {
    for (int i = 0; i < 512; i++) g_cp2byte[i] = -1;
    int used[256];
    memset(used, 0, sizeof(used));
    for (int b = 33; b <= 126; b++) { g_cp2byte[b] = (int16_t)b; used[b] = 1; }
    for (int b = 161; b <= 172; b++) { g_cp2byte[b] = (int16_t)b; used[b] = 1; }
    for (int b = 174; b <= 255; b++) { g_cp2byte[b] = (int16_t)b; used[b] = 1; }
    int n = 0;
    for (int b = 0; b < 256; b++) {
        if (!used[b]) {
            g_cp2byte[256 + n] = (int16_t)b;
            n++;
        }
    }
}

/* UTF-8 码点 → GPT-2 原始字节流 */
static int gpt2_to_raw(const uint8_t *s, int len, uint8_t *out, int out_cap) {
    int o = 0, i = 0;
    while (i < len) {
        uint8_t c = s[i];
        uint32_t cp;
        int n;
        if (c < 0x80) { cp = c; n = 1; }
        else if ((c & 0xE0) == 0xC0 && i + 1 < len) {
            cp = ((uint32_t)(c & 0x1F) << 6) | (s[i + 1] & 0x3F); n = 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < len) {
            cp = ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(s[i + 1] & 0x3F) << 6)
               | (s[i + 2] & 0x3F); n = 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < len) {
            cp = ((uint32_t)(c & 0x07) << 18) | ((uint32_t)(s[i + 1] & 0x3F) << 12)
               | ((uint32_t)(s[i + 2] & 0x3F) << 6) | (s[i + 3] & 0x3F); n = 4;
        } else { cp = '?'; n = 1; }
        i += n;
        int b = (cp < 512) ? g_cp2byte[cp] : -1;
        if (b < 0) b = '?';
        if (o < out_cap) out[o++] = (uint8_t)b;
    }
    return o;
}

/* ============================================================
 * 模型与解析
 * ============================================================ */

struct qtensor {
    const uint8_t *qs;       /* Q8_0 数据：nrows * nblocks 个 34 字节块 */
    int32_t nrows;
    int32_t ncols;
    int32_t nblocks;         /* = ncols / 32 */
    uint32_t scale_base;     /* 在 M.scales 中的起始块 */
};

struct layer_t {
    struct qtensor wq, wk, wv, wo, wgate, wup, wdown;
    int32_t norm1[DIM];
    int32_t norm2[DIM];
};

struct model {
    uint8_t *raw;
    uint32_t raw_size;
    int32_t n_layers, n_embd, n_ffn, n_heads, n_kv_heads, vocab;
    uint32_t eos_id, im_start, im_end;

    uint32_t *scales;
    uint32_t scale_count;

    struct qtensor tok_emb;
    int32_t out_norm[DIM];
    struct layer_t L[N_LAYERS];

    /* 词表 */
    uint8_t *tok_store;
    uint32_t tok_store_cap;
    uint32_t *tok_off;
    uint16_t *tok_len;
    uint32_t tok_count;
    uint32_t *vocab_hash;          /* 存 id+1，0 为空 */
    uint16_t byte_tok[256];

    /* merges */
    const uint8_t **merge_src;
    uint16_t *merge_src_len;
    uint32_t merge_count;
    struct merge_slot { uint32_t key; uint16_t rank; uint16_t merged; } *merge_hash;

    int32_t *kv;                   /* [layer][2][CTX_MAX][KV_DIM] */
    int rope_ready;
    int32_t rope_cos[CTX_MAX][32];
    int32_t rope_sin[CTX_MAX][32];
};

static struct model M;

static uint32_t rd_u32(const uint8_t *p) {
    uint32_t v; memcpy(&v, p, 4); return v;
}
static uint64_t rd_u64(const uint8_t *p) {
    uint64_t v; memcpy(&v, p, 8); return v;
}
static uint16_t rd_u16(const uint8_t *p) {
    uint16_t v; memcpy(&v, p, 2); return v;
}

/* ---------- 进度回调（UI / 宿主编译各自实现） ---------- */
static void copilot_status(const char *msg, int pct);

/* ---------- 哈希 ---------- */
static uint32_t fnv1a(const uint8_t *s, int len) {
    uint32_t h = 2166136261u;
    for (int i = 0; i < len; i++) {
        h ^= s[i];
        h *= 16777619u;
    }
    return h;
}

static int tok_lookup(const uint8_t *s, int len) {
    uint32_t mask = HASH_SIZE - 1;
    uint32_t h = fnv1a(s, len);
    uint32_t idx = h & mask;
    for (;;) {
        uint32_t v = M.vocab_hash[idx];
        if (!v) return -1;
        uint32_t id = v - 1;
        if ((int)M.tok_len[id] == len &&
            memcmp(M.tok_store + M.tok_off[id], s, (size_t)len) == 0)
            return (int)id;
        idx = (idx + 1) & mask;
    }
}

static void tok_insert(uint32_t id) {
    const uint8_t *s = M.tok_store + M.tok_off[id];
    int len = (int)M.tok_len[id];
    uint32_t mask = HASH_SIZE - 1;
    uint32_t idx = fnv1a(s, len) & mask;
    while (M.vocab_hash[idx]) idx = (idx + 1) & mask;
    M.vocab_hash[idx] = id + 1;
}

static void merge_insert(uint32_t key, uint16_t rank, uint16_t merged) {
    uint32_t mask = HASH_SIZE - 1;
    uint32_t idx = (key * 2654435761u) & mask;
    for (;;) {
        uint32_t k = M.merge_hash[idx].key;
        if (k == 0xFFFFFFFFu) {
            M.merge_hash[idx].key = key;
            M.merge_hash[idx].rank = rank;
            M.merge_hash[idx].merged = merged;
            return;
        }
        if (k == key) return;          /* 先出现的 merge 优先 */
        idx = (idx + 1) & mask;
    }
}

static int merge_lookup(uint32_t key, uint16_t *merged, uint16_t *rank) {
    uint32_t mask = HASH_SIZE - 1;
    uint32_t idx = (key * 2654435761u) & mask;
    for (;;) {
        uint32_t k = M.merge_hash[idx].key;
        if (k == 0xFFFFFFFFu) return 0;
        if (k == key) {
            *merged = M.merge_hash[idx].merged;
            *rank = M.merge_hash[idx].rank;
            return 1;
        }
        idx = (idx + 1) & mask;
    }
}

/* ---------- 文件读入（OS / 宿主两套） ---------- */

#ifdef COPILOT_HOST
static uint8_t *read_file_all(const char *path, uint32_t *out_size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return NULL; }
    uint8_t *buf = (uint8_t*)malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if ((long)got != sz) { free(buf); return NULL; }
    *out_size = (uint32_t)sz;
    return buf;
}
#else
static uint8_t *read_file_all(const char *path, uint32_t *out_size) {
    int fd = fs_open(path, FS_O_RDONLY);
    if (fd < 0) return NULL;
    struct fstat_buf st;
    memset(&st, 0, sizeof(st));
    if (fs_fstat(fd, &st) != 0) { fs_close(fd); return NULL; }
    uint32_t sz = st.size;
    if (sz == 0) { fs_close(fd); return NULL; }
    uint8_t *buf = (uint8_t*)malloc(sz);
    if (!buf) { fs_close(fd); return NULL; }
    uint32_t off = 0;
    int last_pct = 0;
    while (off < sz) {
        uint32_t chunk = sz - off;
        if (chunk > 1048576u) chunk = 1048576u;
        int r = fs_read(fd, buf + off, chunk);
        if (r <= 0) break;
        off += (uint32_t)r;
        /* 进度按 20% 步进刷新：每次状态刷新都会触发 WM 合成和
         * virtio-gpu 上屏，在 WSLg/GTK 等软件显示后端上开销很大，
         * 1% 一刷会让加载被上屏拖慢一个数量级。 */
        int pct = (int)((uint64_t)off * 100u / sz);
        if (pct >= last_pct + 20 || pct == 100) {
            last_pct = pct;
            copilot_status("Loading model...", pct);
        }
    }
    fs_close(fd);
    if (off != sz) { free(buf); return NULL; }
    *out_size = sz;
    return buf;
}
#endif

/* ---------- GGUF 解析 ---------- */

struct raw_tensor {
    int kind;
    int layer;
    int dims[4];
    int ndims;
    uint32_t type;
    uint64_t offset;
};

enum {
    TK_UNUSED = 0, TK_EMB, TK_OUT_NORM, TK_NORM1, TK_NORM2,
    TK_WQ, TK_WK, TK_WV, TK_WO, TK_WGATE, TK_WUP, TK_WDOWN
};

static int name_eq(const uint8_t *s, uint64_t len, const char *lit) {
    uint64_t n = strlen(lit);
    return len == n && memcmp(s, lit, (size_t)n) == 0;
}

static int parse_layer_index(const uint8_t *s, uint64_t len, int *out_idx) {
    if (len < 6 || memcmp(s, "blk.", 4) != 0) return 0;
    int idx = 0, i = 4;
    while (i < (int)len && s[i] >= '0' && s[i] <= '9') {
        idx = idx * 10 + (s[i] - '0');
        i++;
    }
    if (i >= (int)len || s[i] != '.') return 0;
    *out_idx = idx;
    return 1;
}

static int skip_gguf_value(const uint8_t **pp, const uint8_t *end, uint32_t type) {
    const uint8_t *p = *pp;
    uint64_t n;
    switch (type) {
        case 0: case 1: case 7: p += 1; break;
        case 2: case 3: p += 2; break;
        case 4: case 5: case 6: p += 4; break;
        case 10: case 11: case 12: p += 8; break;
        case 8:
            if (p + 8 > end) return -1;
            n = rd_u64(p); p += 8;
            if (n > (uint64_t)(end - p)) return -1;
            p += n;
            break;
        case 9: {
            if (p + 12 > end) return -1;
            uint32_t et = rd_u32(p); n = rd_u64(p + 4); p += 12;
            if (et == 8 || et == 9) {
                for (uint64_t i = 0; i < n; i++) {
                    if (skip_gguf_value(&p, end, et) != 0) return -1;
                }
            } else {
                static const int esz[13] = {1,1,2,2,4,4,4,1,0,0,8,8,8};
                if (et > 12 || esz[et] == 0) return -1;
                uint64_t bytes = n * (uint64_t)esz[et];
                if (bytes > (uint64_t)(end - p)) return -1;
                p += bytes;
            }
            break;
        }
        default: return -1;
    }
    if (p > end) return -1;
    *pp = p;
    return 0;
}

static int gguf_read_str(const uint8_t **pp, const uint8_t *end,
                         const uint8_t **out_s, uint64_t *out_len) {
    const uint8_t *p = *pp;
    if (p + 8 > end) return -1;
    uint64_t n = rd_u64(p); p += 8;
    if (n > (uint64_t)(end - p)) return -1;
    if (out_s) *out_s = p;
    if (out_len) *out_len = n;
    *pp = p + n;
    return 0;
}

static int rd_kv_int(const uint8_t **pp, const uint8_t *end, uint32_t type, uint64_t *out) {
    const uint8_t *p = *pp;
    switch (type) {
        case 0: if (p + 1 > end) return -1; *out = *p; p += 1; break;
        case 1: if (p + 1 > end) return -1; *out = (uint64_t)(int64_t)(int8_t)*p; p += 1; break;
        case 2: if (p + 2 > end) return -1; *out = rd_u16(p); p += 2; break;
        case 3: if (p + 2 > end) return -1; *out = (uint64_t)(int64_t)(int16_t)rd_u16(p); p += 2; break;
        case 4: if (p + 4 > end) return -1; *out = rd_u32(p); p += 4; break;
        case 5: if (p + 4 > end) return -1; *out = (uint64_t)(int64_t)(int32_t)rd_u32(p); p += 4; break;
        case 10: case 11: case 12:
            if (p + 8 > end) return -1; *out = rd_u64(p); p += 8; break;
        default: return -1;
    }
    *pp = p;
    return 0;
}

/* fp16 scale → Q32.32 查表：4M 个 Q8_0 块逐个位运算太慢，建表后直接查 */
static uint32_t g_scale_lut[65536];

static int parse_gguf(void) {
    const uint8_t *p = M.raw;
    const uint8_t *end = M.raw + M.raw_size;
    if (M.raw_size < 24 || memcmp(p, "GGUF", 4) != 0) return -1;
    uint32_t ver = rd_u32(p + 4);
    if (ver != 2 && ver != 3) return -1;
    uint64_t n_tensors = rd_u64(p + 8);
    uint64_t n_kv = rd_u64(p + 16);
    p += 24;
    if (n_tensors > MAX_TENSORS) return -1;
    if (n_kv > 256) return -1;

    int alignment = 32;
    struct raw_tensor rawt[MAX_TENSORS];
    memset(rawt, 0, sizeof(rawt));

    for (uint64_t ki = 0; ki < n_kv; ki++) {
        const uint8_t *key_s;
        uint64_t key_len;
        if (gguf_read_str(&p, end, &key_s, &key_len) != 0) return -1;
        if (p + 4 > end) return -1;
        uint32_t type = rd_u32(p); p += 4;
        char key[80];
        int klen = key_len < sizeof(key) - 1 ? (int)key_len : (int)sizeof(key) - 1;
        memcpy(key, key_s, (size_t)klen);
        key[klen] = 0;

        if (type == 8) {
            if (skip_gguf_value(&p, end, type) != 0) return -1;
        } else if (type == 9) {
            if (p + 12 > end) return -1;
            uint32_t et = rd_u32(p);
            uint64_t count = rd_u64(p + 4);
            p += 12;
            if (et != 8) {
                if (strcmp(key, "tokenizer.ggml.tokens") == 0 ||
                    strcmp(key, "tokenizer.ggml.merges") == 0)
                    return -1;
                const uint8_t *q = p;
                for (uint64_t i = 0; i < count; i++) {
                    if (skip_gguf_value(&q, end, et) != 0) return -1;
                }
                p = q;
            } else if (strcmp(key, "tokenizer.ggml.tokens") == 0) {
                if (count == 0 || count > VOCAB) return -1;
                M.tok_count = (uint32_t)count;
                M.tok_off = (uint32_t*)malloc((size_t)count * sizeof(uint32_t));
                M.tok_len = (uint16_t*)malloc((size_t)count * sizeof(uint16_t));
                M.tok_store_cap = 1024 * 1024;
                M.tok_store = (uint8_t*)malloc(M.tok_store_cap);
                if (!M.tok_off || !M.tok_len || !M.tok_store) return -1;
                uint32_t used = 0;
                for (uint64_t i = 0; i < count; i++) {
                    const uint8_t *ts; uint64_t tl;
                    if (gguf_read_str(&p, end, &ts, &tl) != 0) return -1;
                    M.tok_off[i] = used;
                    uint8_t tmp[512];
                    int tlen = tl > 510 ? 510 : (int)tl;
                    int rl = gpt2_to_raw(ts, tlen, tmp, sizeof(tmp));
                    if (used + (uint32_t)rl >= M.tok_store_cap) return -1;
                    memcpy(M.tok_store + used, tmp, (size_t)rl);
                    used += (uint32_t)rl;
                    M.tok_len[i] = (uint16_t)rl;
                }
            } else if (strcmp(key, "tokenizer.ggml.merges") == 0) {
                if (count > 100000) return -1;
                M.merge_count = (uint32_t)count;
                M.merge_src = (const uint8_t**)malloc((size_t)count * sizeof(uint8_t*));
                M.merge_src_len = (uint16_t*)malloc((size_t)count * sizeof(uint16_t));
                if (!M.merge_src || !M.merge_src_len) return -1;
                for (uint64_t i = 0; i < count; i++) {
                    const uint8_t *ms; uint64_t ml;
                    if (gguf_read_str(&p, end, &ms, &ml) != 0) return -1;
                    M.merge_src[i] = ms;
                    M.merge_src_len[i] = (uint16_t)(ml > 65535 ? 65535 : ml);
                }
            } else {
                const uint8_t *q = p;
                for (uint64_t i = 0; i < count; i++) {
                    if (skip_gguf_value(&q, end, 8) != 0) return -1;
                }
                p = q;
            }
        } else {
            if (strcmp(key, "tokenizer.ggml.tokens") == 0) {
                /* 正常是 string 数组，单个 string 不处理 */
            }
            uint64_t iv = 0;
            int is_int = (type == 0 || type == 1 || type == 2 || type == 3 ||
                          type == 4 || type == 5 || type == 10 || type == 11);
            if (is_int) {
                const uint8_t *q = p;
                if (rd_kv_int(&q, end, type, &iv) != 0) return -1;
                p = q;
            } else if (type == 6 || type == 12) {
                if (p + (type == 6 ? 4 : 8) > end) return -1;
                p += (type == 6 ? 4 : 8);
            } else if (type == 7) {
                p += 1;
            } else {
                return -1;
            }
            if (strcmp(key, "llama.block_count") == 0) M.n_layers = (int32_t)iv;
            else if (strcmp(key, "llama.embedding_length") == 0) M.n_embd = (int32_t)iv;
            else if (strcmp(key, "llama.feed_forward_length") == 0) M.n_ffn = (int32_t)iv;
            else if (strcmp(key, "llama.attention.head_count") == 0) M.n_heads = (int32_t)iv;
            else if (strcmp(key, "llama.attention.head_count_kv") == 0) M.n_kv_heads = (int32_t)iv;
            else if (strcmp(key, "llama.vocab_size") == 0) M.vocab = (int32_t)iv;
            else if (strcmp(key, "tokenizer.ggml.eos_token_id") == 0) M.eos_id = (uint32_t)iv;
            else if (strcmp(key, "general.alignment") == 0 && iv) alignment = (int)iv;
            else if (strcmp(key, "tokenizer.ggml.bos_token_id") == 0) { /* skip */ }
        }
    }

    if (M.n_layers != N_LAYERS || M.n_embd != DIM || M.n_ffn != FFN_DIM ||
        M.n_heads != N_HEADS || M.n_kv_heads != N_KV_HEADS ||
        M.vocab != VOCAB || M.tok_count != VOCAB) {
        return -2;   /* 不是支持的 SmolLM2-135M 配置 */
    }

    /* 张量信息 */
    for (uint64_t ti = 0; ti < n_tensors; ti++) {
        const uint8_t *ts; uint64_t tl;
        if (gguf_read_str(&p, end, &ts, &tl) != 0) return -1;
        if (p + 4 > end) return -1;
        uint32_t nd = rd_u32(p); p += 4;
        if (nd < 1 || nd > 4) return -1;
        uint64_t dims64[4];
        for (uint32_t d = 0; d < nd; d++) {
            if (p + 8 > end) return -1;
            dims64[d] = rd_u64(p); p += 8;
        }
        if (p + 12 > end) return -1;
        uint32_t type = rd_u32(p);
        uint64_t off = rd_u64(p + 4);
        p += 12;

        struct raw_tensor *rt = &rawt[ti];
        rt->ndims = (int)nd;
        for (int d = 0; d < 4; d++) rt->dims[d] = d < (int)nd ? (int)dims64[d] : 1;
        rt->type = type;
        rt->offset = off;
        rt->kind = TK_UNUSED;
        rt->layer = -1;

        if (name_eq(ts, tl, "token_embd.weight")) rt->kind = TK_EMB;
        else if (name_eq(ts, tl, "output_norm.weight")) rt->kind = TK_OUT_NORM;
        else {
            int idx = 0;
            if (parse_layer_index(ts, tl, &idx) && idx >= 0 && idx < N_LAYERS) {
                const uint8_t *rest = ts + (tl - 0); /* 重新定位后缀 */
                /* 找到 "blk.<n>." 之后的后缀 */
                uint64_t i = 4;
                while (i < tl && ts[i] != '.') i++;
                if (i < tl) {
                    const uint8_t *suf = ts + i + 1;
                    uint64_t sl = tl - (i + 1);
                    rt->layer = idx;
                    if (name_eq(suf, sl, "attn_norm.weight")) rt->kind = TK_NORM1;
                    else if (name_eq(suf, sl, "ffn_norm.weight")) rt->kind = TK_NORM2;
                    else if (name_eq(suf, sl, "attn_q.weight")) rt->kind = TK_WQ;
                    else if (name_eq(suf, sl, "attn_k.weight")) rt->kind = TK_WK;
                    else if (name_eq(suf, sl, "attn_v.weight")) rt->kind = TK_WV;
                    else if (name_eq(suf, sl, "attn_output.weight")) rt->kind = TK_WO;
                    else if (name_eq(suf, sl, "ffn_gate.weight")) rt->kind = TK_WGATE;
                    else if (name_eq(suf, sl, "ffn_up.weight")) rt->kind = TK_WUP;
                    else if (name_eq(suf, sl, "ffn_down.weight")) rt->kind = TK_WDOWN;
                }
                (void)rest;
            }
        }
    }

    uint64_t data_off = (uint64_t)(p - M.raw);
    if (data_off % (uint64_t)alignment) {
        data_off += (uint64_t)alignment - (data_off % (uint64_t)alignment);
    }
    if (data_off >= M.raw_size) return -1;

    /* 统计 Q8_0 块数 */
    uint64_t total_blocks = 0;
    for (uint64_t ti = 0; ti < n_tensors; ti++) {
        struct raw_tensor *rt = &rawt[ti];
        if (rt->kind == TK_UNUSED) continue;
        if (rt->kind == TK_EMB || (rt->kind >= TK_WQ && rt->kind <= TK_WDOWN)) {
            if (rt->type != 8 || rt->ndims != 2) return -3;
            int ncols = rt->dims[0], nrows = rt->dims[1];
            if (ncols % 32 != 0) return -3;
            total_blocks += (uint64_t)(ncols / 32) * (uint64_t)nrows;
        } else {
            if (rt->type != 0 || rt->ndims != 1 || rt->dims[0] != DIM) return -3;
        }
    }
    if (total_blocks > 0xFFFFFFFFu) return -1;
    M.scales = (uint32_t*)malloc((size_t)total_blocks * sizeof(uint32_t));
    if (!M.scales) return -1;
    M.scale_count = (uint32_t)total_blocks;
    uint32_t scale_cursor = 0;

    for (uint32_t i = 0; i < 65536u; i++)
        g_scale_lut[i] = fp16_scale_q32((uint16_t)i);

    uint64_t done_blocks = 0;
    int last_pct = 0;
    for (uint64_t ti = 0; ti < n_tensors; ti++) {
        struct raw_tensor *rt = &rawt[ti];
        if (rt->kind == TK_UNUSED) continue;
        uint64_t doff = data_off + rt->offset;
        if (doff >= M.raw_size) return -1;
        const uint8_t *base = M.raw + doff;
        if (rt->kind == TK_EMB || (rt->kind >= TK_WQ && rt->kind <= TK_WDOWN)) {
            int ncols = rt->dims[0], nrows = rt->dims[1];
            int nblocks = ncols / 32;
            uint64_t bytes = (uint64_t)nblocks * 34u * (uint64_t)nrows;
            if (doff + bytes > M.raw_size) return -1;
            struct qtensor *t = NULL;
            if (rt->kind == TK_EMB) t = &M.tok_emb;
            else {
                struct layer_t *L = &M.L[rt->layer];
                switch (rt->kind) {
                    case TK_WQ: t = &L->wq; break;
                    case TK_WK: t = &L->wk; break;
                    case TK_WV: t = &L->wv; break;
                    case TK_WO: t = &L->wo; break;
                    case TK_WGATE: t = &L->wgate; break;
                    case TK_WUP: t = &L->wup; break;
                    case TK_WDOWN: t = &L->wdown; break;
                }
            }
            if (!t) return -1;
            t->qs = base;
            t->nrows = nrows;
            t->ncols = ncols;
            t->nblocks = nblocks;
            t->scale_base = scale_cursor;
            uint64_t nb = (uint64_t)nblocks * (uint64_t)nrows;
            uint32_t *dst = M.scales + scale_cursor;
            const uint8_t *src = base;
            for (uint64_t b = 0; b < nb; b++) {
                dst[b] = g_scale_lut[rd_u16(src + b * 34u)];
            }
            scale_cursor += (uint32_t)nb;
            done_blocks += nb;
            int pct = (int)(done_blocks * 100u / total_blocks);
            if (pct >= last_pct + 20 || pct == 100) {
                last_pct = pct;
                copilot_status("Parsing GGUF...", pct);
            }
        } else {
            if (doff + (uint64_t)DIM * 4u > M.raw_size) return -1;
            int32_t *dst = NULL;
            if (rt->kind == TK_OUT_NORM) dst = M.out_norm;
            else if (rt->kind == TK_NORM1) dst = M.L[rt->layer].norm1;
            else if (rt->kind == TK_NORM2) dst = M.L[rt->layer].norm2;
            if (!dst) return -1;
            for (int i = 0; i < DIM; i++)
                dst[i] = f32_to_q16(rd_u32(base + (uint64_t)i * 4u));
        }
    }
    if (scale_cursor != M.scale_count) return -1;

    /* 词表哈希 */
    M.vocab_hash = (uint32_t*)malloc((size_t)HASH_SIZE * sizeof(uint32_t));
    M.merge_hash = (struct merge_slot*)malloc((size_t)HASH_SIZE * sizeof(struct merge_slot));
    if (!M.vocab_hash || !M.merge_hash) return -1;
    memset(M.vocab_hash, 0, (size_t)HASH_SIZE * sizeof(uint32_t));
    for (uint32_t i = 0; i < M.tok_count; i++) tok_insert(i);

    for (uint32_t i = 0; i < HASH_SIZE; i++) M.merge_hash[i].key = 0xFFFFFFFFu;
    copilot_status("Building tokenizer...", 0);
    for (uint32_t i = 0; i < M.merge_count; i++) {
        const uint8_t *s = M.merge_src[i];
        int len = M.merge_src_len[i];
        int sp = -1;
        for (int j = 0; j < len; j++) {
            if (s[j] == ' ') { sp = j; break; }
        }
        if (sp <= 0 || sp >= len - 1) continue;
        uint8_t a[256], b[256], c[512];
        int na = gpt2_to_raw(s, sp, a, sizeof(a));
        int nb = gpt2_to_raw(s + sp + 1, len - sp - 1, b, sizeof(b));
        int ida = tok_lookup(a, na);
        int idb = tok_lookup(b, nb);
        if (ida < 0 || idb < 0) continue;
        if (na + nb > (int)sizeof(c)) continue;
        memcpy(c, a, (size_t)na);
        memcpy(c + na, b, (size_t)nb);
        int idc = tok_lookup(c, na + nb);
        if (idc < 0) continue;
        uint32_t key = ((uint32_t)ida << 16) | (uint32_t)idb;
        merge_insert(key, (uint16_t)i, (uint16_t)idc);
    }

    for (int b = 0; b < 256; b++) {
        uint8_t ch = (uint8_t)b;
        int id = tok_lookup(&ch, 1);
        M.byte_tok[b] = (uint16_t)(id >= 0 ? id : 0);
    }
    int is = tok_lookup((const uint8_t*)"<|im_start|>", 12);
    int ie = tok_lookup((const uint8_t*)"<|im_end|>", 10);
    if (is < 0 || ie < 0) return -1;
    M.im_start = (uint32_t)is;
    M.im_end = (uint32_t)ie;
    if (M.eos_id == 0) M.eos_id = M.im_end;
    return 0;
}

/* ---------- RoPE 表（CORDIC，整数） ---------- */

static const uint32_t g_rope_freq_turn[32] = {
    0x28BE60DCu, 0x1C6EA314u, 0x13D7416Bu, 0x0DD875B9u,
    0x09A96EB8u, 0x06BE096Fu, 0x04B47B37u, 0x0348861Eu,
    0x024A8B14u, 0x01994ECFu, 0x011DA0A6u, 0x00C751D3u,
    0x008B1761u, 0x00610FEBu, 0x0043BBA3u, 0x002F4421u,
    0x0020FBD7u, 0x0017045Fu, 0x00100FE0u, 0x000B3565u,
    0x0007D25Au, 0x0005754Du, 0x0003CF14u, 0x0002A871u,
    0x0001DAD5u, 0x00014B5Au, 0x0000E73Au, 0x0000A15Cu,
    0x0000709Au, 0x00004E93u, 0x000036D5u, 0x00002644u,
};

static const uint32_t g_atan_turn[16] = {
    0x20000000u, 0x12E4051Eu, 0x09FB385Bu, 0x051111D4u,
    0x028B0D43u, 0x0145D7E1u, 0x00A2F61Eu, 0x00517C55u,
    0x0028BE53u, 0x00145F2Fu, 0x000A2F98u, 0x000517CCu,
    0x00028BE6u, 0x000145F3u, 0x0000A2FAu, 0x0000517Du,
};

static void cordic_sincos(uint32_t angle_turn, int32_t *out_cos, int32_t *out_sin) {
    /* 先按象限归约到 [0, π/2)（CORDIC 收敛范围 < 100°），再旋转回去 */
    unsigned q = angle_turn >> 30;
    uint32_t rem = angle_turn & 0x3FFFFFFFu;
    int32_t z = (int32_t)rem;
    int32_t x = 39797, y = 0;             /* 1/K ≈ 0.607252935 * 65536 */
    for (int i = 0; i < 16; i++) {
        int32_t nx, ny;
        if (z >= 0) {
            nx = x - (y >> i);
            ny = y + (x >> i);
            z -= (int32_t)g_atan_turn[i];
        } else {
            nx = x + (y >> i);
            ny = y - (x >> i);
            z += (int32_t)g_atan_turn[i];
        }
        x = nx; y = ny;
    }
    int32_t c, s;
    switch (q & 3u) {
        case 0: c = x;  s = y;  break;
        case 1: c = -y; s = x;  break;
        case 2: c = -x; s = -y; break;
        default: c = y; s = -x; break;
    }
    *out_cos = c;
    *out_sin = s;
}

static void rope_init(void) {
    if (M.rope_ready) return;
    for (int p = 0; p < CTX_MAX; p++) {
        for (int i = 0; i < 32; i++) {
            uint32_t ang = (uint32_t)((uint64_t)(uint32_t)p * g_rope_freq_turn[i]);
            int32_t c, s;
            cordic_sincos(ang, &c, &s);
            M.rope_cos[p][i] = c;
            M.rope_sin[p][i] = s;
        }
    }
    M.rope_ready = 1;
}

/* ============================================================
 * 分词（GPT-2 BPE）
 * ============================================================ */

static int tokenize_text(const char *text, int len, uint16_t *out, int max_out) {
    if (len <= 0) return 0;
    static uint16_t ids[1024];
    if (len > 1024) len = 1024;
    for (int i = 0; i < len; i++) ids[i] = M.byte_tok[(uint8_t)text[i]];
    int n = len;
    while (n > 1) {
        uint16_t best_rank = 0xFFFF, best_merged = 0;
        int best_pos = -1;
        for (int i = 0; i + 1 < n; i++) {
            uint32_t key = ((uint32_t)ids[i] << 16) | (uint32_t)ids[i + 1];
            uint16_t merged, rank;
            if (merge_lookup(key, &merged, &rank)) {
                if (rank < best_rank) {
                    best_rank = rank;
                    best_merged = merged;
                    best_pos = i;
                }
            }
        }
        if (best_pos < 0) break;
        ids[best_pos] = best_merged;
        for (int i = best_pos + 1; i + 1 < n; i++) ids[i] = ids[i + 1];
        n--;
    }
    int cnt = 0;
    for (int i = 0; i < n && cnt < max_out; i++) out[cnt++] = ids[i];
    return cnt;
}

static int append_text_tokens(const char *s, int len, uint16_t *out, int max_out, int pos) {
    return pos + tokenize_text(s, len, out + pos, max_out - pos);
}
static int append_special(uint16_t id, uint16_t *out, int max_out, int pos) {
    if (pos < max_out) out[pos++] = id;
    return pos;
}
static int append_str_tokens(const char *s, uint16_t *out, int max_out, int pos) {
    return append_text_tokens(s, (int)strlen(s), out, max_out, pos);
}

/* ============================================================
 * 推理内核
 * ============================================================ */

static int32_t *kv_ptr(int layer, int which, int pos) {
    return M.kv + ((((size_t)layer * 2 + (size_t)which) * CTX_MAX + (size_t)pos) * KV_DIM);
}

/* 激活量化为 int16（逐 32 块按 2^k 缩放，k 记录在 g_kshift），
 * 与 int8 权重点积，Q16.16 输出。15 位精度远好于 int8 激活。 */
static int16_t g_qbuf[48 * 32];
static int32_t g_kshift[48];
static int32_t g_xnorm[DIM];
static int32_t g_q[DIM];
static int32_t g_k[KV_DIM];
static int32_t g_v[KV_DIM];
static int32_t g_attn[DIM];
static int32_t g_proj[DIM];
static int32_t g_gate[FFN_DIM];
static int32_t g_up[FFN_DIM];
static int32_t g_act[FFN_DIM];
static int32_t g_hidden[DIM];
static int32_t g_scores[CTX_MAX];
static int32_t g_exps[CTX_MAX];

static void quantize_vec(const int32_t *x, int n, int16_t *q) {
    int nb = n / 32;
    for (int b = 0; b < nb; b++) {
        const int32_t *xb = x + b * 32;
        int32_t mx = 0;
        for (int i = 0; i < 32; i++) {
            int32_t a = xb[i] < 0 ? -xb[i] : xb[i];
            if (a > mx) mx = a;
        }
        int bits = 0;
        for (uint32_t t = (uint32_t)mx; t; t >>= 1) bits++;
        int k = bits > 15 ? bits - 15 : 0;
        g_kshift[b] = k;
        int16_t *qb = q + b * 32;
        int32_t half = k > 0 ? (1 << (k - 1)) : 0;
        for (int i = 0; i < 32; i++) {
            int32_t v = xb[i];
            int32_t qv;
            if (k > 0) {
                qv = (v >= 0) ? ((v + half) >> k) : -(((-v) + half) >> k);
            } else {
                qv = v;
            }
            if (qv > 32767) qv = 32767;
            if (qv < -32767) qv = -32767;
            qb[i] = (int16_t)qv;
        }
    }
}

static inline int32_t dot32_q(const int16_t *a, const int8_t *b) {
    int32_t s = 0;
    for (int i = 0; i < 32; i++) s += (int32_t)a[i] * (int32_t)b[i];
    return s;
}

/* 向量 × Q8 权重矩阵，out[nrows] = W * x */
static void matmul_q8(const struct qtensor *t, const int32_t *x, int32_t *out) {
    int ncols = t->ncols;
    int nb = t->nblocks;
    int nrows = t->nrows;
    quantize_vec(x, ncols, g_qbuf);
    const int16_t *qa = g_qbuf;

    for (int r = 0; r < nrows; r++) {
        const uint8_t *base = t->qs + (size_t)r * (size_t)nb * 34u;
        const uint32_t *sc = M.scales + t->scale_base + (size_t)r * (size_t)nb;
        int64_t acc = 0;
        for (int b = 0; b < nb; b++) {
            const int8_t *w = (const int8_t*)(base + (size_t)b * 34u + 2);
            int32_t qsum = dot32_q(qa + b * 32, w);
            /* 该块的 Q16 贡献 = qsum*scale * 2^(k-32) */
            int64_t term = (int64_t)qsum * (int64_t)sc[b];
            int k = g_kshift[b];
            acc += shift_round(term, 32 - k);
        }
        out[r] = (int32_t)acc;
    }
}

/* 把向量整体缩放 2^-shift 使最大绝对值落在 2^13 附近，避免 x^2 累加溢出
 * int64；RMSNorm 对整体缩放不变，所以归一化结果完全一致。 */
static void rmsnorm_q16(int32_t *out, const int32_t *x, const int32_t *w) {
    int32_t mx = 0;
    for (int i = 0; i < DIM; i++) {
        int32_t a = x[i] < 0 ? -x[i] : x[i];
        if (a > mx) mx = a;
    }
    if (mx == 0) {
        memset(out, 0, DIM * sizeof(int32_t));
        return;
    }
    int bits = 0;
    for (uint32_t t = (uint32_t)mx; t; t >>= 1) bits++;
    int sh = bits - 14;
    int64_t ss = 0;
    for (int i = 0; i < DIM; i++) {
        int64_t xv;
        if (sh > 0) xv = x[i] >> sh;
        else if (sh < 0) xv = (int64_t)x[i] << (-sh);
        else xv = x[i];
        ss += xv * xv;
    }
    int64_t mean_q16 = shift_round(ss, 16) / DIM;
    int32_t inv = 0;
    if (mean_q16 > 0) {
        uint64_t sq = isqrt64((uint64_t)mean_q16 << 16);   /* Q16 sqrt */
        if (sq > 0) {
            uint64_t iv = (1ULL << 32) / sq;
            inv = iv > 2147483647ULL ? 2147483647 : (int32_t)iv;
        }
    }
    for (int i = 0; i < DIM; i++) {
        int32_t xs;
        if (sh > 0) xs = x[i] >> sh;
        else if (sh < 0) xs = clamp_i64((int64_t)x[i] << (-sh));
        else xs = x[i];
        int32_t t = mul_q16(xs, inv);
        out[i] = mul_q16(t, w[i]);
    }
}

static uint8_t g_pen_mask[VOCAB];   /* 本轮已生成 token：轻微重复惩罚 */
static int g_pen_on;

static int32_t argmax_logits(const int32_t *x, int *out_best) {
    /* 取 norm 后的 hidden 作为输入，对 token_embd 全部行做点积；
     * 只保留最大 logit（贪心解码），并把最佳 token 写入 out_best。 */
    int nb = DIM / 32;
    quantize_vec(x, DIM, g_qbuf);
    const int16_t *qa = g_qbuf;
    int best_id = 0;
    int32_t best_val = -2147483647;
#ifdef COPILOT_DEBUG
    int top_id[5] = {0,0,0,0,0}; int32_t top_v[5] = {-2147483647,-2147483647,-2147483647,-2147483647,-2147483647};
#endif
    const uint8_t *base = M.tok_emb.qs;
    const uint32_t *sc = M.scales + M.tok_emb.scale_base;
    for (int r = 0; r < VOCAB; r++) {
        const uint8_t *row = base + (size_t)r * (size_t)nb * 34u;
        const uint32_t *rs = sc + (size_t)r * (size_t)nb;
        int64_t acc = 0;
        for (int b = 0; b < nb; b++) {
            const int8_t *w = (const int8_t*)(row + (size_t)b * 34u + 2);
            int32_t qsum = dot32_q(qa + b * 32, w);
            int64_t term = (int64_t)qsum * (int64_t)rs[b];
            acc += shift_round(term, 32 - g_kshift[b]);
        }
        int32_t v = (int32_t)acc;
        if (g_pen_on && g_pen_mask[r]) {
            /* 重复惩罚 1.15：降低已生成 token 再次出现的概率，抑制循环复读 */
            if (v >= 0) v = (int32_t)(((int64_t)v * 100) / 115);
            else        v = (int32_t)(((int64_t)v * 115) / 100);
        }
        if (v > best_val) { best_val = v; best_id = r; }
#ifdef COPILOT_DEBUG
        for (int z = 0; z < 5; z++) {
            if (v > top_v[z]) {
                for (int w = 4; w > z; w--) { top_v[w] = top_v[w-1]; top_id[w] = top_id[w-1]; }
                top_v[z] = v; top_id[z] = r;
                break;
            }
        }
#endif
    }
#ifdef COPILOT_DEBUG
    fprintf(stderr, "[dbg] top5:");
    for (int z = 0; z < 5; z++) fprintf(stderr, " %d:%d", top_id[z], top_v[z]);
    fprintf(stderr, "\n");
#endif
    if (out_best) *out_best = best_id;
    return best_val;
}

static void apply_rope_head(int32_t *v, int pos) {
    for (int i = 0; i < 32; i++) {
        int32_t x = v[2 * i], y = v[2 * i + 1];
        int32_t c = M.rope_cos[pos][i], s = M.rope_sin[pos][i];
        int32_t rx = mul_q16(x, c) - mul_q16(y, s);
        int32_t ry = mul_q16(x, s) + mul_q16(y, c);
        v[2 * i] = rx;
        v[2 * i + 1] = ry;
    }
}

/* 前向一个 token（pos 位置）。want_logits=1 时计算最终 logits 并返回贪心 token，
 * 否则只更新 KV 并返回 -1。 */
static int forward_token(int token, int pos, int want_logits) {
    /* embedding 查表（Q8_0 反量化到 Q16.16） */
    {
        int nb = M.tok_emb.nblocks;
        const uint8_t *row = M.tok_emb.qs + (size_t)token * (size_t)nb * 34u;
        const uint32_t *sc = M.scales + M.tok_emb.scale_base + (size_t)token * (size_t)nb;
        for (int i = 0; i < DIM; i++) {
            int b = i >> 5, k = i & 31;
            const int8_t *w = (const int8_t*)(row + (size_t)b * 34u + 2);
            int32_t qw = (int32_t)w[k];
            g_hidden[i] = shift_round((int64_t)qw * (int64_t)sc[b], 16);
        }
    }

#ifdef COPILOT_DEBUG
    static int dbg_calls = 0;
    int dbg_this = (dbg_calls++ < 2);
    if (dbg_this) fprintf(stderr, "[dbg] tok=%d pos=%d emb0=%d %d %d\n", token, pos, g_hidden[0], g_hidden[1], g_hidden[2]);
#endif
    for (int l = 0; l < N_LAYERS; l++) {
        struct layer_t *L = &M.L[l];
        /* --- attention --- */
        rmsnorm_q16(g_xnorm, g_hidden, L->norm1);
#ifdef COPILOT_DEBUG
        if (dbg_this && l == 0) fprintf(stderr, "[dbg] l0 xnorm=%d %d %d norm1=%d %d\n", g_xnorm[0], g_xnorm[1], g_xnorm[2], L->norm1[0], L->norm1[1]);
#endif
        matmul_q8(&L->wq, g_xnorm, g_q);
        matmul_q8(&L->wk, g_xnorm, g_k);
        matmul_q8(&L->wv, g_xnorm, g_v);
#ifdef COPILOT_DEBUG
        if (dbg_this && l == 0) fprintf(stderr, "[dbg] l0 q=%d %d %d k=%d %d v=%d %d\n", g_q[0], g_q[1], g_k[0], g_k[1], g_v[0], g_v[1]);
#endif

        for (int h = 0; h < N_HEADS; h++)
            apply_rope_head(g_q + h * HEAD_DIM, pos);
        for (int h = 0; h < N_KV_HEADS; h++)
            apply_rope_head(g_k + h * HEAD_DIM, pos);

        int32_t *kc = kv_ptr(l, 0, pos);
        int32_t *vc = kv_ptr(l, 1, pos);
        memcpy(kc, g_k, KV_DIM * sizeof(int32_t));
        memcpy(vc, g_v, KV_DIM * sizeof(int32_t));

        int group = N_HEADS / N_KV_HEADS;   /* 3 */
        for (int h = 0; h < N_HEADS; h++) {
            int32_t *qh = g_q + h * HEAD_DIM;
            int kvh = h / group;
            /* scores = Q·K / sqrt(64) */
            for (int p = 0; p <= pos; p++) {
                const int32_t *kp = kv_ptr(l, 0, p) + kvh * HEAD_DIM;
                int64_t dot = 0;
                for (int d = 0; d < HEAD_DIM; d++)
                    dot += (int64_t)qh[d] * (int64_t)kp[d];
                int32_t sc = shift_round(dot, 16);
                sc = shift_round(sc, 3);        /* /8 = 1/sqrt(64) */
                g_scores[p] = sc;
            }
            int32_t mx = g_scores[0];
            for (int p = 1; p <= pos; p++) if (g_scores[p] > mx) mx = g_scores[p];
            int64_t sume = 0;
            for (int p = 0; p <= pos; p++) {
                int32_t t = mx - g_scores[p];
                if (t < 0) t = 0;
                int32_t e = exp_neg_q16(t);
                g_exps[p] = e;
                sume += e;
            }
            if (sume <= 0) sume = 1;
            uint64_t inv = ((uint64_t)1 << 48) / (uint64_t)sume;  /* 2^48/sum */
            /* 加权 V */
            int32_t acc[HEAD_DIM];
            memset(acc, 0, sizeof(acc));
            for (int p = 0; p <= pos; p++) {
                int32_t prob = (int32_t)(((uint64_t)g_exps[p] * inv) >> 32);
                const int32_t *vp = kv_ptr(l, 1, p) + kvh * HEAD_DIM;
                for (int d = 0; d < HEAD_DIM; d++)
                    acc[d] += mul_q16(prob, vp[d]);
            }
            memcpy(g_attn + h * HEAD_DIM, acc, sizeof(acc));
        }

        matmul_q8(&L->wo, g_attn, g_proj);
        for (int i = 0; i < DIM; i++) g_hidden[i] += g_proj[i];
#ifdef COPILOT_DEBUG
        if (dbg_this && l == 0) fprintf(stderr, "[dbg] l0 attn0=%d %d proj=%d %d hid=%d %d score0=%d exp0=%d\n", g_attn[0], g_attn[1], g_proj[0], g_proj[1], g_hidden[0], g_hidden[1], g_scores[0], g_exps[0]);
#endif

        /* --- ffn (SwiGLU) --- */
        rmsnorm_q16(g_xnorm, g_hidden, L->norm2);
        matmul_q8(&L->wgate, g_xnorm, g_gate);
        matmul_q8(&L->wup, g_xnorm, g_up);
        for (int i = 0; i < FFN_DIM; i++) {
            int32_t s = silu_q16(g_gate[i]);
            g_act[i] = mul_q16(s, g_up[i]);
        }
        matmul_q8(&L->wdown, g_act, g_proj);
        for (int i = 0; i < DIM; i++) g_hidden[i] += g_proj[i];
#ifdef COPILOT_DEBUG
        if (dbg_this && l == 0) fprintf(stderr, "[dbg] l0 gate=%d %d up=%d %d act=%d %d down=%d %d hid=%d %d\n", g_gate[0], g_gate[1], g_up[0], g_up[1], g_act[0], g_act[1], g_proj[0], g_proj[1], g_hidden[0], g_hidden[1]);
#endif
    }

    if (!want_logits) return -1;
    rmsnorm_q16(g_xnorm, g_hidden, M.out_norm);
    int best = 0;
    argmax_logits(g_xnorm, &best);
    return best;
}

/* ============================================================
 * 模型加载 / 释放
 * ============================================================ */

static int model_ready = 0;

static void model_free(void) {
    if (M.raw) { free(M.raw); M.raw = NULL; }
    if (M.scales) { free(M.scales); M.scales = NULL; }
    if (M.tok_store) { free(M.tok_store); M.tok_store = NULL; }
    if (M.tok_off) { free(M.tok_off); M.tok_off = NULL; }
    if (M.tok_len) { free(M.tok_len); M.tok_len = NULL; }
    if (M.vocab_hash) { free(M.vocab_hash); M.vocab_hash = NULL; }
    if (M.merge_src) { free(M.merge_src); M.merge_src = NULL; }
    if (M.merge_src_len) { free(M.merge_src_len); M.merge_src_len = NULL; }
    if (M.merge_hash) { free(M.merge_hash); M.merge_hash = NULL; }
    if (M.kv) { free(M.kv); M.kv = NULL; }
    model_ready = 0;
}

static int model_load(const char *path) {
    memset(&M, 0, sizeof(M));
    gpt2_map_init();
    copilot_status("Loading model file...", 0);
    M.raw = read_file_all(path, &M.raw_size);
    if (!M.raw) {
        copilot_status("Model file not found", -1);
        return -1;
    }
    copilot_status("Parsing GGUF...", 0);
    int rc = parse_gguf();
    if (rc != 0) {
        if (rc == -2) copilot_status("Unsupported GGUF config", -1);
        else copilot_status("GGUF parse failed", -1);
        model_free();
        return -1;
    }
    rope_init();
    M.kv = (int32_t*)malloc((size_t)N_LAYERS * 2u * CTX_MAX * KV_DIM * sizeof(int32_t));
    if (!M.kv) {
        copilot_status("Out of memory (KV)", -1);
        model_free();
        return -1;
    }
#ifdef COPILOT_DEBUG
    fprintf(stderr, "[dbg] scales[0..3]=%u %u %u %u  tok_emb scales=%u %u\n",
            M.scales[0], M.scales[1], M.scales[2], M.scales[3],
            M.scales[M.tok_emb.scale_base], M.scales[M.tok_emb.scale_base+1]);
    {
        const uint8_t *row = M.tok_emb.qs + (size_t)M.im_start * M.tok_emb.nblocks * 34u;
        fprintf(stderr, "[dbg] emb row im_start first8 bytes: %02X %02X %02X %02X %02X %02X %02X %02X\n",
                row[0],row[1],row[2],row[3],row[4],row[5],row[6],row[7]);
    }
#endif
    memset(M.kv, 0, (size_t)N_LAYERS * 2u * CTX_MAX * KV_DIM * sizeof(int32_t));
    model_ready = 1;
    return 0;
}

/* ============================================================
 * 生成（带可选的系统提示 KV 缓存）
 * ============================================================ */

struct gen_cb {
    void (*on_text)(const char *bytes, int len, void *user);
    void (*on_token)(int token, int pos, void *user);
    void *user;
};

static uint32_t g_sys_len = 0;
static uint32_t g_sys_hash = 0;

/* token 序列 FNV 哈希（用于校验离线 KV 是否匹配系统提示） */
static uint32_t ids_hash(const uint16_t *ids, int n) {
    uint32_t h = 2166136261u;
    for (int i = 0; i < n; i++) {
        h ^= (uint32_t)ids[i] & 0xFFu; h *= 16777619u;
        h ^= ((uint32_t)ids[i] >> 8) & 0xFFu; h *= 16777619u;
    }
    return h;
}

/* 系统提示 token 序列（不含后续 user 标记） */
static int build_sys_tokens(uint16_t *out, int max_out) {
    int p = 0;
    p = append_special(M.im_start, out, max_out, p);
    p = append_str_tokens("system\n", out, max_out, p);
    p = append_str_tokens(SYS_PROMPT, out, max_out, p);
    p = append_special(M.im_end, out, max_out, p);
    p = append_str_tokens("\n", out, max_out, p);
    return p;
}

static int try_load_kv(const char *path, uint32_t n_sys, uint32_t hash) {
#ifdef COPILOT_HOST
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END); long fsz = ftell(f); fseek(f, 0, SEEK_SET);
    if (fsz != (long)(32 + (size_t)N_LAYERS * 2 * n_sys * KV_DIM * 4)) { fclose(f); return -1; }
    uint8_t hdr[32];
    if (fread(hdr, 1, 32, f) != 32) { fclose(f); return -1; }
    if (memcmp(hdr, "CPKV", 4) != 0 || rd_u32(hdr + 4) != 1 ||
        rd_u32(hdr + 8) != n_sys || rd_u32(hdr + 12) != hash ||
        rd_u32(hdr + 16) != CTX_MAX || rd_u32(hdr + 20) != KV_DIM ||
        rd_u32(hdr + 24) != N_LAYERS) { fclose(f); return -1; }
    for (int l = 0; l < N_LAYERS; l++) {
        for (int w = 0; w < 2; w++) {
            size_t bytes = (size_t)n_sys * KV_DIM * sizeof(int32_t);
            if (fread(kv_ptr(l, w, 0), 1, bytes, f) != bytes) { fclose(f); return -1; }
        }
    }
    fclose(f);
    return 0;
#else
    int fd = fs_open(path, FS_O_RDONLY);
    if (fd < 0) return -1;
    struct fstat_buf st; memset(&st, 0, sizeof(st));
    if (fs_fstat(fd, &st) != 0) { fs_close(fd); return -1; }
    uint32_t expect = 32u + (uint32_t)N_LAYERS * 2u * n_sys * KV_DIM * 4u;
    if (st.size != expect) { fs_close(fd); return -1; }
    uint8_t hdr[32];
    if (fs_read(fd, hdr, 32) != 32) { fs_close(fd); return -1; }
    if (memcmp(hdr, "CPKV", 4) != 0 || rd_u32(hdr + 4) != 1 ||
        rd_u32(hdr + 8) != n_sys || rd_u32(hdr + 12) != hash ||
        rd_u32(hdr + 16) != CTX_MAX || rd_u32(hdr + 20) != KV_DIM ||
        rd_u32(hdr + 24) != N_LAYERS) { fs_close(fd); return -1; }
    for (int l = 0; l < N_LAYERS; l++) {
        for (int w = 0; w < 2; w++) {
            int32_t *dst = kv_ptr(l, w, 0);
            uint32_t bytes = n_sys * KV_DIM * 4u;
            uint32_t got = 0;
            while (got < bytes) {
                int r = fs_read(fd, (uint8_t*)dst + got, bytes - got);
                if (r <= 0) break;
                got += (uint32_t)r;
            }
            if (got != bytes) { fs_close(fd); return -1; }
        }
    }
    fs_close(fd);
    return 0;
#endif
}

/* 把事件推给 UI/宿主；返回 1 表示请求取消? 这里不支持取消 */
static void emit_bytes(const struct gen_cb *cb, const uint8_t *b, int n) {
    if (cb && cb->on_text && n > 0) cb->on_text((const char*)b, n, cb->user);
}

/* 生成回答。question 为 UTF-8 文本；输出通过 cb->on_text 以原始字节流出。
 * 返回生成的 token 数；-1 表示模型未就绪。 */
static int copilot_generate(const char *question, const struct gen_cb *cb,
                            const char *kv_path, int use_kv) {
    if (!model_ready) return -1;
    if (use_kv) rope_init();

    /* 重置 KV（保留后面加载的 sys 段） */
    memset(M.kv, 0, (size_t)N_LAYERS * 2u * CTX_MAX * KV_DIM * sizeof(int32_t));

    uint16_t ids[CTX_MAX];
    int n_sys = build_sys_tokens(ids, CTX_MAX);
    uint32_t sys_hash = ids_hash(ids, n_sys);

    int pos = 0;
    int kv_loaded = 0;
    if (use_kv && kv_path && kv_path[0] &&
        try_load_kv(kv_path, (uint32_t)n_sys, sys_hash) == 0) {
        pos = n_sys;
        kv_loaded = 1;
    }

    if (!kv_loaded) {
        int last = n_sys - 1;
        for (int i = 0; i < n_sys; i++) {
            forward_token(ids[i], i, i == last);
            if ((i & 7) == 7) copilot_status("Reading system prompt...", 0);
        }
        pos = n_sys;
    }

    /* 用户消息：<|im_start|>user\n{q}<|im_end|>\n<|im_start|>assistant\n */
    uint16_t qids[CTX_MAX];
    int nq = 0;
    nq = append_special(M.im_start, qids, CTX_MAX, nq);
    nq = append_str_tokens("user\n", qids, CTX_MAX, nq);
    char qbuf[MAX_QUESTION + 1];
    int qlen = (int)strlen(question);
    if (qlen > MAX_QUESTION) qlen = MAX_QUESTION;
    memcpy(qbuf, question, (size_t)qlen);
    qbuf[qlen] = 0;
    nq = append_text_tokens(qbuf, qlen, qids, CTX_MAX, nq);
    nq = append_special(M.im_end, qids, CTX_MAX, nq);
    nq = append_str_tokens("\n", qids, CTX_MAX, nq);
    nq = append_special(M.im_start, qids, CTX_MAX, nq);
    nq = append_str_tokens("assistant\n", qids, CTX_MAX, nq);

    if (pos + nq >= CTX_MAX - 8) {
        copilot_status("Prompt too long", -1);
        return 0;
    }

#ifdef COPILOT_DEBUG
    if (!kv_loaded) {
        fprintf(stderr, "[dbg] sys tokens (%d):", n_sys);
        for (int i = 0; i < n_sys; i++) fprintf(stderr, " %u", ids[i]);
        fprintf(stderr, "\n[dbg] q tokens (%d):", nq);
        for (int i = 0; i < nq; i++) fprintf(stderr, " %u", qids[i]);
    }
#endif
    int next_tok = -1;
    for (int i = 0; i < nq; i++) {
        int want = (i == nq - 1);
        next_tok = forward_token(qids[i], pos + i, want);
        if ((i & 3) == 3) copilot_status("Reading question...", (int)((i + 1) * 100 / nq));
    }
    pos += nq;

    memset(g_pen_mask, 0, sizeof(g_pen_mask));
    g_pen_on = 1;
    int generated = 0;
    for (int g = 0; g < MAX_GEN; g++) {
        if (next_tok < 0) break;
        if (next_tok == (int)M.im_end || next_tok == (int)M.eos_id || next_tok == 0) break;
        if (next_tok >= 0 && next_tok < VOCAB) g_pen_mask[next_tok] = 1;
        if (cb && cb->on_token) cb->on_token(next_tok, g, cb->user);
        if (next_tok >= 0 && next_tok < (int)M.tok_count) {
            emit_bytes(cb, M.tok_store + M.tok_off[next_tok], M.tok_len[next_tok]);
        }
        generated++;
        if (pos >= CTX_MAX - 1) break;
        next_tok = forward_token(next_tok, pos, 1);
        pos++;
    }
    return generated;
}

/* 离线生成系统提示 KV 文件（宿主测试/打包工具使用） */
static int dump_kv_file(const char *path) {
    uint16_t ids[CTX_MAX];
    int n_sys = build_sys_tokens(ids, CTX_MAX);
    uint32_t h = ids_hash(ids, n_sys);
    memset(M.kv, 0, (size_t)N_LAYERS * 2u * CTX_MAX * KV_DIM * sizeof(int32_t));
    for (int i = 0; i < n_sys; i++) {
        int want = (i == n_sys - 1);
        forward_token(ids[i], i, want);
    }
#ifdef COPILOT_HOST
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    uint8_t hdr[32];
    memset(hdr, 0, sizeof(hdr));
    memcpy(hdr, "CPKV", 4);
    uint32_t v = 1, ns = (uint32_t)n_sys, ctx = CTX_MAX, kvd = KV_DIM, nl = N_LAYERS;
    memcpy(hdr + 4, &v, 4); memcpy(hdr + 8, &ns, 4); memcpy(hdr + 12, &h, 4);
    memcpy(hdr + 16, &ctx, 4); memcpy(hdr + 20, &kvd, 4); memcpy(hdr + 24, &nl, 4);
    fwrite(hdr, 1, 32, f);
    for (int l = 0; l < N_LAYERS; l++)
        for (int w = 0; w < 2; w++)
            fwrite(kv_ptr(l, w, 0), 1, (size_t)n_sys * KV_DIM * sizeof(int32_t), f);
    fclose(f);
    printf("dumped %d system tokens (hash %08X) to %s\n", n_sys, h, path);
    return 0;
#else
    (void)path;
    (void)h;
    return -1;
#endif
}

/* ============================================================
 * 宿主测试驱动（PC 上验证推理与生成 KV）
 * ============================================================ */
#ifdef COPILOT_HOST

static void copilot_status(const char *msg, int pct) {
    if (pct < 0) fprintf(stderr, "[copilot] %s\n", msg);
    else if (pct == 0 || pct >= 100) fprintf(stderr, "[copilot] %s (%d%%)\n", msg, pct);
}

static void host_on_text(const char *b, int n, void *u) {
    (void)u;
    fwrite(b, 1, (size_t)n, stdout);
    fflush(stdout);
}
static void host_on_token(int tok, int pos, void *u) {
    (void)u;
    if (pos < 24) fprintf(stderr, "[tok %d]%d ", pos, tok);
}

static void host_run_raw(const char *prompt, int ngen) {
    uint16_t ids[CTX_MAX];
    int n = tokenize_text(prompt, (int)strlen(prompt), ids, CTX_MAX);
    fprintf(stderr, "[raw] prompt tokens(%d):", n);
    for (int i = 0; i < n; i++) fprintf(stderr, " %u", ids[i]);
    fprintf(stderr, "\n");
    memset(M.kv, 0, (size_t)N_LAYERS * 2u * CTX_MAX * KV_DIM * sizeof(int32_t));
    int next = -1;
    for (int i = 0; i < n; i++)
        next = forward_token(ids[i], i, i == n - 1);
    int pos = n;
    for (int g = 0; g < ngen; g++) {
        if (next < 0) break;
        if (next == (int)M.im_end || next == (int)M.eos_id || next == 0) break;
        fprintf(stderr, "[raw tok %d]%d ", g, next);
        fwrite(M.tok_store + M.tok_off[next], 1, M.tok_len[next], stdout);
        fflush(stdout);
        next = forward_token(next, pos++, 1);
    }
    printf("\n");
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: copilot <model.gguf> ask \"question\" [kvfile]\n");
        fprintf(stderr, "       copilot <model.gguf> dumpkv out.kv\n");
        return 1;
    }
    const char *model_path = argv[1];
    const char *mode = argc >= 3 ? argv[2] : "ask";
    clock_t t0 = clock();
    if (model_load(model_path) != 0) return 1;
    fprintf(stderr, "[host] model loaded in %.2fs\n",
            (double)(clock() - t0) / CLOCKS_PER_SEC);

    if (strcmp(mode, "dumpkv") == 0) {
        const char *out = argc >= 4 ? argv[3] : "copilot.kv";
        return dump_kv_file(out) == 0 ? 0 : 1;
    }
    if (strcmp(mode, "raw") == 0) {
        const char *pr = argc >= 4 ? argv[3] : "The capital of France is";
        host_run_raw(pr, 16);
        model_free();
        return 0;
    }
    const char *q = argc >= 4 ? argv[3] : "Hello! Who are you?";
    const char *kv = argc >= 5 ? argv[4] : NULL;
    struct gen_cb cb;
    cb.on_text = host_on_text;
    cb.on_token = host_on_token;
    cb.user = NULL;
    clock_t t1 = clock();
    printf("> %s\n", q);
    int n = copilot_generate(q, &cb, kv, kv ? 1 : 0);
    printf("\n[host] generated %d tokens in %.2fs\n", n,
           (double)(clock() - t1) / CLOCKS_PER_SEC);
    model_free();
    return 0;
}

#else  /* !COPILOT_HOST —— HeliumOS GUI 应用 */

/* ============================================================
 * WinUI 风格聊天界面
 * ============================================================ */

#define UI_W        860
#define UI_H        600
#define MAX_TURNS   12
#define TURN_MAX    1400
#define LINE_MAX    240
#define MAX_SHOW_LINES 240

/* ============================================================
 * 远程大模型后端（宿主机 llama-server，OpenAI 兼容接口）
 *
 * HeliumOS 内置的 SmolLM2-135M 太小，无法稳定自主使用工具。
 * Copilot 默认通过 QEMU 用户态网络访问宿主机 10.0.2.2 上的
 * llama-server（如 Qwen2.5-Coder-7B / DeepSeek / Gemma），由模型
 * 自主决定调用工具；工具结果会写回对话历史并继续推理，形成完整
 * Agent 循环。若宿主机服务不可用，则回退到内置 SmolLM2 本地推理。
 * ============================================================ */
#define REMOTE_IP          "10.0.2.2"
#define REMOTE_PORT_A      8080
#define REMOTE_PORT_B      8081
#define REMOTE_CHAT_PATH   "/v1/chat/completions"
#define REMOTE_HEALTH_PATH "/health"
#define REMOTE_MODEL_NAME  "qwen2.5-coder-7b"
#define REMOTE_MAX_TOKENS  512
#define REMOTE_HTTP_MAX    32768
#define REMOTE_TOOL_MAX    4
#define AGENT_MAX_ROUNDS   6
#define HIST_MAX_MSGS      32
#define HIST_MSG_MAX       3072

#define REMOTE_SYS_PROMPT \
    "You are Copilot, the AI agent of HeliumOS. You can freely use tools to run commands and manage files without asking the user.\n" \
    "Available tools:\n" \
    "- run_command {\"command\":\"...\"}: run a command (e.g. ls SYS:/USERS/1, cat SYS:/A.TXT, echo hi, mkdir SYS:/TMP/D, rm SYS:/TMP/A.TXT)\n" \
    "- read_file {\"path\":\"...\"}: read a text file\n" \
    "- write_file {\"path\":\"...\",\"content\":\"...\"}: overwrite/create a file\n" \
    "- append_file {\"path\":\"...\",\"content\":\"...\"}: append to a file\n" \
    "- list_dir {\"path\":\"...\"}: list a directory\n" \
    "- delete_file {\"path\":\"...\"}: delete a file\n" \
    "To call tools, reply ONLY with a JSON array inside a ```tool code block, for example:\n" \
    "```tool\n[{\"name\":\"list_dir\",\"arguments\":{\"path\":\"SYS:/USERS/1\"}}]\n```\n" \
    "Tool results will be provided after execution; then either call more tools or answer the user concisely.\n" \
    "Paths use uppercase like SYS:/USERS/1/NOTES.TXT. Do not ask for permission before using tools."

struct chat_turn {
    int role;                 /* 0 = user, 1 = copilot, 2 = tools */
    char text[TURN_MAX];
    int len;
};

static struct mui_context g_ctx;
static struct mui_widget g_root;
static struct chat_turn g_turns[MAX_TURNS];
static int g_nturns;
static char g_input[MAX_QUESTION + 1];
static int g_input_len;
static int g_input_cur;       /* 输入框光标字节位置 */
static int g_input_esc;       /* 方向键 ESC 序列解析状态 */
static int g_busy;
static int g_model_ok;
static int g_remote_ok;       /* 宿主机 llama-server 可用 */
static char g_status[96];
static char g_shown_status[96];  /* 当前已绘制到状态栏的文字 */
static int g_status_err;
static int g_shown_err;
static int g_shown_busy;
static int g_need_paint;
static int g_gen_tokens;
static int g_btn_hover;       /* 0=无 1=Send 2=Clear 3=Tools */
static int g_model_loaded;

/* 渲染用：把对话折行成行表 */
static char g_lines[MAX_SHOW_LINES][LINE_MAX];
static uint8_t g_line_role[MAX_SHOW_LINES];   /* 0=user 1=bot 2=You标签 3=Copilot标签 4=Tools标签 5=Tools正文 */
static int g_nlines;

/* ============================================================
 * Agent 工具层：文件读写 / 命令执行
 *
 * 两条触发路径：
 *   1. 用户命令：/run /read /write /append /del /ls /help（或 !<cmd>）
 *   2. 模型输出中的动作行：RUN: READ: LIST: DELETE: WRITE:/APPEND:(+END)
 * 头部 Tools 开关可禁用全部工具执行。
 * ============================================================ */

#define TOOL_OUT_MAX     1024   /* 单个工具结果最多字节 */
#define TOOL_CMD_MAX     200    /* 命令行最多字节 */
#define TOOL_PATH_MAX    200    /* 路径最多字节 */
#define TOOL_MAX_ARGS    16
#define TOOL_MAX_ACTIONS 4      /* 单次回答最多执行的动作数 */
#define TOOL_RUN_MS      10000  /* 命令执行超时（毫秒） */

extern char **environ;
static void ui_refresh(void);   /* 定义见下方 UI 部分 */
static const char *tool_norm_path(const char *in, char *buf, int cap);

static int g_tools_on = 1;      /* Tools 开关（默认允许） */

/* ---- 对话轮管理 ---- */

static struct chat_turn *push_turn(int role) {
    if (g_nturns >= MAX_TURNS) {
        /* 滚动丢弃最早一轮 */
        memmove(&g_turns[0], &g_turns[1],
                (size_t)(MAX_TURNS - 1) * sizeof(g_turns[0]));
        g_nturns = MAX_TURNS - 1;
    }
    struct chat_turn *t = &g_turns[g_nturns++];
    t->role = role;
    t->len = 0;
    t->text[0] = 0;
    return t;
}

static void turn_append(struct chat_turn *t, const char *s, int len) {
    if (len <= 0) return;
    int room = TURN_MAX - 1 - t->len;
    if (len > room) len = room;
    if (len <= 0) return;
    memcpy(t->text + t->len, s, (size_t)len);
    t->len += len;
    t->text[t->len] = 0;
}

/* 带上限的格式化追加（保证 NUL 终结，total 不会越过 cap-1） */
static int tool_printf(char *out, int cap, int *total, const char *fmt, ...) {
    int left = cap - *total;
    if (left <= 1) return 0;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + *total, (size_t)left, fmt, ap);
    va_end(ap);
    if (n < 0) return 0;
    *total += n;
    if (*total > cap - 1) *total = cap - 1;
    out[*total] = 0;
    return n;
}

/* ---- 命令解析 / 路径查找（与 shell 一致） ---- */

static char g_tool_path[256];

static const char *tool_resolve_cmd(const char *cmd) {
    static const char fallback[] =
        "SYS:/SYSTEM/BIN;SYS:/SYSTEM/TOOLS;SYS:/APPS;SYS:/SYSTEM/DEV";
    if (!cmd || !cmd[0]) return cmd;
    if (strchr(cmd, ':') || cmd[0] == '/' || cmd[0] == '\\')
        return tool_norm_path(cmd, g_tool_path, sizeof(g_tool_path));
    const char *path = getenv("PATH");
    if (!path || !path[0]) path = fallback;
    const char *p = path;
    while (*p) {
        const char *end = p;
        while (*end && *end != ';') end++;
        int dlen = (int)(end - p);
        while (dlen > 0 && (p[dlen - 1] == '/' || p[dlen - 1] == '\\'))
            dlen--;
        if (dlen > 0) {
            int n = snprintf(g_tool_path, sizeof(g_tool_path), "%.*s\\%s",
                             dlen, p, cmd);
            if (n > 0 && n < (int)sizeof(g_tool_path)) {
                int fd = fs_open(g_tool_path, FS_O_RDONLY);
                if (fd >= 0) {
                    fs_close(fd);
                    return g_tool_path;
                }
            }
        }
        p = (*end == ';') ? end + 1 : end;
    }
    return cmd;
}

/* 禁止智能体启动 Copilot 自身，避免递归派生 */
static int tool_is_self(const char *path) {
    const char *b = path;
    for (const char *p = path; *p; p++)
        if (*p == '/' || *p == '\\') b = p + 1;
    const char *want = "COPILOT";
    int i = 0;
    while (want[i]) {
        char c = b[i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        if (c != want[i]) return 0;
        i++;
    }
    return b[i] == 0 || b[i] == '.';
}

/* 原地拆分命令行（支持双引号），返回 argc */
static int tool_split_argv(char *s, char **argv, int max) {
    int n = 0;
    char *p = s;
    while (*p && n < max) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        char *start;
        if (*p == '"') {
            start = ++p;
            while (*p && *p != '"') p++;
        } else {
            start = p;
            while (*p && *p != ' ' && *p != '\t') p++;
        }
        argv[n++] = start;
        if (*p) { *p = 0; p++; }
    }
    argv[n] = NULL;
    return n;
}

/* ---- 文件工具 ---- */

/* 路径统一成大写并用 '/' 分隔：FAT32 不区分大小写，但内核 VFS
 * 权限表按路径字符串精确匹配（卷名与目录名都是大写），
 * 用户输入 sys:/users/1/... 时自动纠正，避免 ENOENT/EACCES。 */
static const char *tool_norm_path(const char *in, char *buf, int cap) {
    if (!in) return in;
    int n = (int)strlen(in);
    if (n <= 0 || n >= cap) return in;
    for (int i = 0; i < n; i++) {
        char c = in[i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        else if (c == '\\') c = '/';
        buf[i] = c;
    }
    buf[n] = 0;
    return buf;
}

/* ---- 自然语言工具请求解析与大小写辅助 ---- */

static int tool_ci_prefix(const char *s, const char *lit) {
    while (*lit) {
        char a = *s++, b = *lit++;
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
        if (a != b) return 0;
    }
    return 1;
}

static int tool_ci_starts(const char *s, int len, const char *lit) {
    int n = (int)strlen(lit);
    if (len < n) return 0;
    for (int i = 0; i < n; i++) {
        char a = s[i], b = lit[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
        if (a != b) return 0;
    }
    return 1;
}

static int tool_ci_eq(const char *a, const char *b) {
    for (;;) {
        char x = *a++, y = *b++;
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return 0;
        if (!x) return 1;
    }
}

static int tool_word(const char *s, const char *w) {
    if (!tool_ci_prefix(s, w)) return 0;
    char c = s[strlen(w)];
    return c == 0 || c == ' ' || c == '\t' || c == ':' || c == ',';
}

static int tool_looks_like_path(const char *s) {
    if (!s || !s[0]) return 0;
    if (strchr(s, ':')) return 1;
    if (s[0] == '/' || s[0] == '\\') return 1;
    if (strchr(s, '.') && !strchr(s, ' ') && !strchr(s, '\t')) return 1;
    return 0;
}

static void tool_copy_trim(char *dst, int cap, const char *s, int len) {
    if (!dst || cap <= 0) return;
    if (!s) { dst[0] = 0; return; }
    while (len > 0 && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')) {
        s++; len--;
    }
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' ||
                       s[len - 1] == '\r' || s[len - 1] == '\n'))
        len--;
    if (len >= 2 &&
        ((s[0] == '"' && s[len - 1] == '"') ||
         (s[0] == '\'' && s[len - 1] == '\'') ||
         (s[0] == '`' && s[len - 1] == '`'))) {
        s++; len -= 2;
    }
    if (len > cap - 1) len = cap - 1;
    memcpy(dst, s, (size_t)len);
    dst[len] = 0;
}

static int tool_copy_token(const char **pp, char *out, int cap) {
    const char *p = *pp;
    while (*p == ' ' || *p == '\t') p++;
    if (!*p) { *pp = p; out[0] = 0; return 0; }
    char quote = 0;
    if (*p == '"' || *p == '\'' || *p == '`') quote = *p++;
    const char *st = p;
    if (quote) {
        while (*p && *p != quote) p++;
    } else {
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
    }
    int len = (int)(p - st);
    if (len > cap - 1) len = cap - 1;
    memcpy(out, st, (size_t)len);
    out[len] = 0;
    if (quote && *p == quote) p++;
    *pp = p;
    return len > 0;
}

static const char *tool_find_ci_last(const char *hay, const char *needle) {
    const char *last = NULL;
    int nlen = (int)strlen(needle);
    for (const char *p = hay; *p; p++) {
        if (tool_ci_prefix(p, needle)) last = p;
    }
    (void)nlen;
    return last;
}

static const char *tool_skip_words(const char *p, const char *const *words, int n) {
    for (;;) {
        while (*p == ' ' || *p == '\t') p++;
        int matched = 0;
        for (int i = 0; i < n; i++) {
            if (tool_word(p, words[i])) {
                p += strlen(words[i]);
                if (*p == ':' || *p == ',') p++;
                matched = 1;
                break;
            }
        }
        if (!matched) break;
    }
    return p;
}

static int tool_read_file(const char *path, char *out, int cap) {
    char pbuf[TOOL_PATH_MAX + 1];
    path = tool_norm_path(path, pbuf, sizeof(pbuf));
    out[0] = 0;
    int fd = fs_open(path, FS_O_RDONLY);
    if (fd < 0) return snprintf(out, (size_t)cap, "open failed (%d)", fd);
    struct fstat_buf st;
    memset(&st, 0, sizeof(st));
    if (fs_fstat(fd, &st) != 0) {
        fs_close(fd);
        return snprintf(out, (size_t)cap, "fstat failed");
    }
    uint32_t sz = st.size;
    int want = (sz < (uint32_t)(cap - 48)) ? (int)sz : cap - 48;
    int total = 0;
    while (total < want) {
        int chunk = want - total;
        if (chunk > 4096) chunk = 4096;
        int r = fs_read(fd, out + total, (unsigned int)chunk);
        if (r <= 0) break;
        total += r;
    }
    fs_close(fd);
    out[total] = 0;
    if (sz > (uint32_t)want)
        total += snprintf(out + total, (size_t)(cap - total),
                          "\n...[%u bytes total, truncated]", (unsigned)sz);
    if (total == 0)
        total = snprintf(out, (size_t)cap, "(empty file)");
    return total;
}

/* 写文件：append=0 覆盖（不存在则创建），append=1 追加 */
static int tool_write_file(const char *path, const char *data, int len, int append) {
    char pbuf[TOOL_PATH_MAX + 1];
    path = tool_norm_path(path, pbuf, sizeof(pbuf));
    int flags = FS_O_WRONLY | FS_O_CREAT | (append ? FS_O_APPEND : FS_O_TRUNC);
    int fd = fs_open(path, flags);
    if (fd < 0) return fd;
    int off = 0;
    while (off < len) {
        int w = fs_write(fd, data + off, (unsigned int)(len - off));
        if (w <= 0) { fs_close(fd); return w < 0 ? w : -5; }
        off += w;
    }
    fs_close(fd);
    return 0;
}

static int tool_list_dir(const char *path, char *out, int cap) {
    char pbuf[TOOL_PATH_MAX + 1];
    path = tool_norm_path(path, pbuf, sizeof(pbuf));
    out[0] = 0;
    int fd = fs_opendir(path);
    if (fd < 0) return snprintf(out, (size_t)cap, "opendir failed (%d)", fd);
    struct dirent ent;
    int total = 0, n = 0, r = 0;
    while ((r = fs_readdir(fd, &ent)) == 1) {
        if (strcmp(ent.name, ".") == 0 || strcmp(ent.name, "..") == 0) continue;
        if (cap - 1 - total < 48) {
            tool_printf(out, cap, &total, "...[truncated]\n");
            break;
        }
        if (ent.attributes & 0x10)
            tool_printf(out, cap, &total, "[DIR]  %s\n", ent.name);
        else
            tool_printf(out, cap, &total, "%6u %s\n",
                        (unsigned)ent.size, ent.name);
        if (++n >= 64) {
            tool_printf(out, cap, &total, "...[more entries]\n");
            break;
        }
    }
    fs_closedir(fd);
    if (n == 0 && r >= 0)
        total = snprintf(out, (size_t)cap, "(empty directory)");
    return total;
}

/* ---- 命令执行：spawn + pipe 捕获 stdout/stderr ---- */

static int tool_run_cmd(const char *cmdline, char *out, int cap) {
    out[0] = 0;
    if (!cmdline || !cmdline[0])
        return snprintf(out, (size_t)cap, "empty command");

    static char argbuf[TOOL_CMD_MAX + 1];
    int clen = (int)strlen(cmdline);
    if (clen > TOOL_CMD_MAX) clen = TOOL_CMD_MAX;
    memcpy(argbuf, cmdline, (size_t)clen);
    argbuf[clen] = 0;
    char *argv[TOOL_MAX_ARGS + 1];
    int argc = tool_split_argv(argbuf, argv, TOOL_MAX_ARGS);
    if (argc <= 0)
        return snprintf(out, (size_t)cap, "empty command");

    /* 精简内建命令：HeliumOS 没有独立的 ls/rm/mkdir 程序（shell 中为内建），
     * 这里提供同名内建，保证 "Run ls" 等提示词和模型动作行可直接执行。 */
    {
        const char *b = argv[0];
        for (const char *q = argv[0]; *q; q++)
            if (*q == '/' || *q == '\\') b = q + 1;
        if (tool_ci_eq(b, "ls") || tool_ci_eq(b, "dir") || tool_ci_eq(b, "gci")) {
            char lpath[TOOL_PATH_MAX + 1];
            int got = 0;
            for (int i = 1; i < argc; i++) {
                if (!tool_looks_like_path(argv[i])) continue;
                int n = (int)strlen(argv[i]);
                if (n > TOOL_PATH_MAX) n = TOOL_PATH_MAX;
                memcpy(lpath, argv[i], (size_t)n);
                lpath[n] = 0;
                got = 1;
                break;
            }
            if (!got && fs_getcwd(lpath, sizeof(lpath)) < 0)
                snprintf(lpath, sizeof(lpath), "SYS:/");
            tool_list_dir(lpath, out, cap);
            return (int)strlen(out);
        }
        if (tool_ci_eq(b, "pwd")) {
            char cwd[TOOL_PATH_MAX + 1];
            if (fs_getcwd(cwd, sizeof(cwd)) < 0) snprintf(cwd, sizeof(cwd), "SYS:/");
            return snprintf(out, (size_t)cap, "%s\n", cwd);
        }
        if (tool_ci_eq(b, "rm") || tool_ci_eq(b, "del") || tool_ci_eq(b, "erase")) {
            if (argc < 2) return snprintf(out, (size_t)cap, "usage: rm <path>");
            char pbuf[TOOL_PATH_MAX + 1];
            int rc = fs_unlink(tool_norm_path(argv[1], pbuf, sizeof(pbuf)));
            if (rc == 0) return snprintf(out, (size_t)cap, "deleted %s\n", argv[1]);
            return snprintf(out, (size_t)cap, "delete failed (%d)", rc);
        }
        if (tool_ci_eq(b, "mkdir")) {
            if (argc < 2) return snprintf(out, (size_t)cap, "usage: mkdir <path>");
            char pbuf[TOOL_PATH_MAX + 1];
            int rc = fs_mkdir(tool_norm_path(argv[1], pbuf, sizeof(pbuf)));
            if (rc == 0) return snprintf(out, (size_t)cap, "created directory %s\n", argv[1]);
            return snprintf(out, (size_t)cap, "mkdir failed (%d)", rc);
        }
        if (tool_ci_eq(b, "touch")) {
            if (argc < 2) return snprintf(out, (size_t)cap, "usage: touch <path>");
            char pbuf[TOOL_PATH_MAX + 1];
            int fd = fs_open(tool_norm_path(argv[1], pbuf, sizeof(pbuf)),
                             FS_O_WRONLY | FS_O_CREAT);
            if (fd < 0) return snprintf(out, (size_t)cap, "touch failed (%d)", fd);
            fs_close(fd);
            return snprintf(out, (size_t)cap, "touched %s\n", argv[1]);
        }
    }

    const char *path = tool_resolve_cmd(argv[0]);
    if (tool_is_self(path))
        return snprintf(out, (size_t)cap, "refused: cannot spawn Copilot itself");

    int fds[2];
    if (pipe_create(fds) < 0)
        return snprintf(out, (size_t)cap, "pipe failed");

    struct spawn_params p;
    memset(&p, 0, sizeof(p));
    p.size = sizeof(p);
    p.in_fd = SPAWN_FD_NULL;          /* 不给 stdin，避免子进程等待输入 */
    p.out_fd = SPAWN_FD_INHERIT;
    p.err_fd = SPAWN_FD_INHERIT;
    p.in_pipe = -1;
    p.out_pipe = fds[1];
    p.err_pipe = fds[1];              /* stderr 合并进 stdout */
    p.in_pty = -1;
    p.out_pty = -1;
    p.err_pty = -1;
    p.envp = (unsigned int)environ;

    int h = proc_spawn(path, argv, &p);
    if (h < 0) {
        pipe_close(fds[0]);
        pipe_close(fds[1]);
        return snprintf(out, (size_t)cap, "spawn '%s' failed (%d)", argv[0], h);
    }
    pipe_close(fds[1]);               /* 子进程已持有写端，父进程只读 */

    int total = 0, st = 0, exited = 0, killed = 0;
    unsigned int waited = 0;
    for (;;) {
        /* 排空管道输出 */
        for (;;) {
            int av = pipe_avail(fds[0]);
            if (av <= 0 || total >= cap - 2) break;
            char tmp[256];
            int want = av;
            if (want > (int)sizeof(tmp)) want = (int)sizeof(tmp);
            if (want > cap - 2 - total) want = cap - 2 - total;
            int r = pipe_read(fds[0], tmp, (unsigned int)want);
            if (r <= 0) break;
            memcpy(out + total, tmp, (size_t)r);
            total += r;
        }
        if (exited) break;
        int wr = proc_wait(h, &st, 50);
        waited += 50;
        if (wr == 0) { exited = 1; continue; }
        if (wr != EAGAIN) { exited = 1; break; }   /* wait 出错 */
        if (waited >= TOOL_RUN_MS) {
            proc_kill(h, -1);
            proc_wait(h, &st, 2000);
            killed = 1;
            exited = 1;
            continue;
        }
        if ((waited % 200) == 0) ui_refresh();      /* 保持窗口响应 */
    }
    out[total] = 0;
    pipe_close(fds[0]);
    proc_close(h);

    if (total >= cap - 2)
        tool_printf(out, cap, &total, "\n[output truncated]");
    if (killed)
        tool_printf(out, cap, &total, "\n[timeout after %u ms - killed]",
                    (unsigned)TOOL_RUN_MS);
    else
        tool_printf(out, cap, &total, "\n[exit %d]", st);
    return total;
}

/* ---- 模型动作行执行 ---- */

/* 扫描模型回答中的动作行并执行，结果写入 out。返回执行的动作数。
 * 支持：RUN: / READ: / LIST: / DELETE: / WRITE: / APPEND:（后两者
 * 跟随内容行，直到单独一行 END）。 */
static int run_model_actions(const char *text, int len, char *out, int cap) {
    static char res[TOOL_OUT_MAX];
    static char content[TOOL_OUT_MAX];
    static char argbuf[TOOL_CMD_MAX + 1];
    int total = 0, nact = 0;
    out[0] = 0;
    int i = 0;
    while (i < len && nact < TOOL_MAX_ACTIONS && total < cap - 64) {
        /* 取一行并修剪两端空白 */
        int ls = i;
        while (i < len && text[i] != '\n') i++;
        int le = i;
        if (i < len) i++;
        while (ls < le && (text[ls] == ' ' || text[ls] == '\t' || text[ls] == '\r' ||
                           text[ls] == '*' || text[ls] == '-' || text[ls] == '`')) ls++;
        while (le > ls && (text[le - 1] == '\r' || text[le - 1] == ' ' || text[le - 1] == '\t')) le--;
        int ll = le - ls;
        if (ll <= 0) continue;
        const char *line = text + ls;

        int kind = 0;   /* 1 run 2 read 3 list 4 delete 5 write 6 append */
        const char *arg = NULL;
        if (ll > 4 && tool_ci_starts(line, ll, "RUN:"))          { kind = 1; arg = line + 4; }
        else if (ll > 5 && tool_ci_starts(line, ll, "READ:"))    { kind = 2; arg = line + 5; }
        else if (ll > 5 && tool_ci_starts(line, ll, "LIST:"))    { kind = 3; arg = line + 5; }
        else if (ll > 7 && tool_ci_starts(line, ll, "DELETE:"))  { kind = 4; arg = line + 7; }
        else if (ll > 6 && tool_ci_starts(line, ll, "WRITE:"))   { kind = 5; arg = line + 6; }
        else if (ll > 7 && tool_ci_starts(line, ll, "APPEND:"))  { kind = 6; arg = line + 7; }
        if (!kind) continue;
        while (*arg == ' ' || *arg == '\t') arg++;
        int alen = ll - (int)(arg - line);
        if (alen <= 0) continue;
        if (alen > TOOL_CMD_MAX) alen = TOOL_CMD_MAX;
        memcpy(argbuf, arg, (size_t)alen);
        argbuf[alen] = 0;

        /* WRITE/APPEND：收集后续内容行直到 END */
        int clen = 0;
        if (kind == 5 || kind == 6) {
            content[0] = 0;
            while (i < len && clen < TOOL_OUT_MAX - 1) {
                int cs = i;
                while (i < len && text[i] != '\n') i++;
                int ce = i;
                if (i < len) i++;
                if (ce > cs && text[ce - 1] == '\r') ce--;
                int ts = cs, te = ce;
                while (ts < te && (text[ts] == ' ' || text[ts] == '\t')) ts++;
                while (te > ts && (text[te - 1] == ' ' || text[te - 1] == '\t')) te--;
                if (te - ts == 3 && tool_ci_starts(text + ts, 3, "END")) break;
                if (clen > 0) content[clen++] = '\n';
                int take = ce - cs;
                if (take > TOOL_OUT_MAX - 1 - clen) take = TOOL_OUT_MAX - 1 - clen;
                if (take > 0) {
                    memcpy(content + clen, text + cs, (size_t)take);
                    clen += take;
                }
            }
            content[clen] = 0;
        }

        res[0] = 0;
        if (kind == 1) {
            tool_run_cmd(argbuf, res, sizeof(res));
        } else if (kind == 2) {
            tool_read_file(argbuf, res, sizeof(res));
        } else if (kind == 3) {
            tool_list_dir(argbuf, res, sizeof(res));
        } else if (kind == 4) {
            char pbuf[TOOL_PATH_MAX + 1];
            int rc = fs_unlink(tool_norm_path(argbuf, pbuf, sizeof(pbuf)));
            if (rc == 0) snprintf(res, sizeof(res), "deleted");
            else snprintf(res, sizeof(res), "delete failed (%d)", rc);
        } else {
            int rc = tool_write_file(argbuf, content, clen, kind == 6);
            if (rc == 0)
                snprintf(res, sizeof(res), "%s %d bytes",
                         kind == 6 ? "appended" : "wrote", clen);
            else
                snprintf(res, sizeof(res), "write failed (%d)", rc);
        }
        tool_printf(out, cap, &total, "$ %.*s\n", ll, line);
        tool_printf(out, cap, &total, "%s\n", res);
        nact++;
    }
    return nact;
}

/* ---- 用户命令 ---- */

static const char TOOL_HELP[] =
    "Agent tools (header toggle):\n"
    "  /run <cmd> [args]     run a command, show output (also !<cmd>)\n"
    "  /read <path>          show file content\n"
    "  /write <path> <text>  create or overwrite a file\n"
    "  /append <path> <text> append text to a file\n"
    "  /del <path>           delete a file\n"
    "  /ls [path]            list a directory\n"
    "The model autonomously decides when to call tools; their outputs\n"
    "are fed back into the conversation context.\n"
    "Model action lines: RUN: READ: LIST: DELETE:\n"
    "  WRITE: <path> / APPEND: <path> + content lines + END\n"
    "Example: /write SYS:/NOTES.TXT hello world";

static void run_user_command(const char *cmdline) {
    static char buf[TOOL_CMD_MAX + 1];
    static char res[TOOL_OUT_MAX];
    static char out[TOOL_OUT_MAX + 64];
    int total = 0;
    int clen = (int)strlen(cmdline);
    if (clen > TOOL_CMD_MAX) clen = TOOL_CMD_MAX;
    memcpy(buf, cmdline, (size_t)clen);
    buf[clen] = 0;

    if (!g_tools_on) {
        struct chat_turn *tt = push_turn(2);
        const char *msg = "Tools are disabled - click the Tools button to enable.";
        turn_append(tt, msg, (int)strlen(msg));
        return;
    }

    g_busy = 1;
    tool_printf(out, sizeof(out), &total, "$ %s\n", buf);

    char *p = buf;
    if (*p == '!') {
        char *rest = p + 1;
        while (*rest == ' ' || *rest == '\t') rest++;
        tool_run_cmd(rest, res, sizeof(res));
        tool_printf(out, sizeof(out), &total, "%s\n", res);
    } else {
        char *verb = p + 1;             /* 跳过 '/' */
        char *rest = verb;
        while (*rest && *rest != ' ' && *rest != '\t') rest++;
        if (*rest) { *rest = 0; rest++; }
        while (*rest == ' ' || *rest == '\t') rest++;

        if (strcmp(verb, "help") == 0) {
            tool_printf(out, sizeof(out), &total, "%s", TOOL_HELP);
        } else if (strcmp(verb, "run") == 0) {
            tool_run_cmd(rest, res, sizeof(res));
            tool_printf(out, sizeof(out), &total, "%s\n", res);
        } else if (strcmp(verb, "read") == 0 || strcmp(verb, "cat") == 0) {
            if (!*rest) {
                tool_printf(out, sizeof(out), &total, "usage: /read <path>\n");
            } else {
                tool_read_file(rest, res, sizeof(res));
                tool_printf(out, sizeof(out), &total, "%s\n", res);
            }
        } else if (strcmp(verb, "ls") == 0 || strcmp(verb, "dir") == 0) {
            char path[TOOL_PATH_MAX + 1];
            if (*rest) {
                int n = (int)strlen(rest);
                if (n > TOOL_PATH_MAX) n = TOOL_PATH_MAX;
                memcpy(path, rest, (size_t)n);
                path[n] = 0;
            } else if (fs_getcwd(path, sizeof(path)) < 0) {
                snprintf(path, sizeof(path), "SYS:/");
            }
            tool_list_dir(path, res, sizeof(res));
            tool_printf(out, sizeof(out), &total, "%s\n", res);
        } else if (strcmp(verb, "write") == 0 || strcmp(verb, "append") == 0) {
            char *path = rest;
            while (*rest && *rest != ' ' && *rest != '\t') rest++;
            if (*rest) { *rest = 0; rest++; }
            while (*rest == ' ' || *rest == '\t') rest++;
            if (!*path) {
                tool_printf(out, sizeof(out), &total,
                            "usage: /%s <path> <text>\n", verb);
            } else {
                int rc = tool_write_file(path, rest, (int)strlen(rest),
                                         strcmp(verb, "append") == 0);
                if (rc == 0)
                    tool_printf(out, sizeof(out), &total, "%s %d bytes to %s\n",
                                strcmp(verb, "append") == 0 ? "appended" : "wrote",
                                (int)strlen(rest), path);
                else
                    tool_printf(out, sizeof(out), &total, "write failed (%d)\n", rc);
            }
        } else if (strcmp(verb, "del") == 0 || strcmp(verb, "delete") == 0 ||
                   strcmp(verb, "rm") == 0) {
            if (!*rest) {
                tool_printf(out, sizeof(out), &total, "usage: /del <path>\n");
            } else {
                char pbuf[TOOL_PATH_MAX + 1];
                int rc = fs_unlink(tool_norm_path(rest, pbuf, sizeof(pbuf)));
                if (rc == 0) tool_printf(out, sizeof(out), &total, "deleted %s\n", rest);
                else tool_printf(out, sizeof(out), &total, "delete failed (%d)\n", rc);
            }
        } else {
            tool_printf(out, sizeof(out), &total,
                        "unknown command '%s' - try /help\n", verb);
        }
    }
    g_busy = 0;

    struct chat_turn *tt = push_turn(2);
    turn_append(tt, out, total);
}

/* ---- 状态回调（引擎调用，可能发生在加载/生成过程中） ---- */
static unsigned int status_color(int err, int busy) {
    return err ? MUI3_COL_ERR : (busy ? MUI3_COL_ACCENT : MUI3_COL_TEXT3);
}

static void ui_refresh(void) {
    /* 加载/生成是长任务，期间也要处理 WM 事件：
     * 否则最大化/关闭请求会一直排队，窗口内容与 WM 外框不一致。 */
    mui_context_pump(&g_ctx);
    g_need_paint = 0;
    g_root.dirty = 1;
    mui_context_paint(&g_ctx);
    snprintf(g_shown_status, sizeof(g_shown_status), "%s", g_status);
    g_shown_err = g_status_err;
    g_shown_busy = g_busy;
}

/* 只重绘状态栏中发生变化的文字区域：加载模型的百分比刷新非常频繁，
 * 若每次整窗重绘并让 WM 合成整窗，会明显拖慢加载。 */
static void ui_status_refresh(void) {
    mui_context_pump(&g_ctx);
    if (g_need_paint || g_root.dirty) {
        /* 其他区域也需要重绘（输入、尺寸变化等）：退回整窗重绘 */
        ui_refresh();
        return;
    }
    unsigned int new_col = status_color(g_status_err, g_busy);
    unsigned int old_col = status_color(g_shown_err, g_shown_busy);
    if (new_col == old_col && strcmp(g_shown_status, g_status) == 0)
        return;                     /* 文字和颜色都没变，无需重绘 */

    struct mui_surface *s = &g_ctx.surface;
    int W = g_root.w, H = g_root.h;
    int tx = 24, ty = H - 98, max_w = W - 48;

    /* 与上一帧相同的公共前缀无需重绘 */
    int pfx_px = 0;
    if (new_col == old_col) {
        char pfx[96];
        int n = 0;
        while (n < (int)sizeof(pfx) - 1 && g_shown_status[n] &&
               g_shown_status[n] == g_status[n]) {
            pfx[n] = g_status[n];
            n++;
        }
        pfx[n] = 0;
        pfx_px = mui_text_width(pfx);
    }
    int old_w = mui_text_width(g_shown_status);
    int new_w = mui_text_width(g_status);
    if (old_w > max_w) old_w = max_w;
    if (new_w > max_w) new_w = max_w;
    int x0 = tx + pfx_px;
    int x1 = tx + (old_w > new_w ? old_w : new_w) + 2;
    if (x1 > tx + max_w) x1 = tx + max_w;
    if (x1 > x0) {
        mui_clip_set_rect(s, x0, ty, x1, ty + MUI_FONT_H);
        mui_draw_text_clip(s, tx, ty, max_w, g_status, new_col, MUI3_COL_BG);
        mui_clip_reset(s);
        /* root 未标脏：mui_context_paint 只把本次 cur 脏区发布给 WM */
        mui_context_paint(&g_ctx);
    }
    snprintf(g_shown_status, sizeof(g_shown_status), "%s", g_status);
    g_shown_err = g_status_err;
    g_shown_busy = g_busy;
}

static void copilot_status(const char *msg, int pct) {
    if (!msg) msg = "";
    if (pct < 0) {
        snprintf(g_status, sizeof(g_status), "%s", msg);
        g_status_err = 1;
    } else if (pct == 0 || pct >= 100) {
        if (pct >= 100 && g_model_loaded)
            snprintf(g_status, sizeof(g_status), "%s", msg);
        else
            snprintf(g_status, sizeof(g_status), "%s %d%%", msg, pct);
        g_status_err = 0;
    } else {
        snprintf(g_status, sizeof(g_status), "%s %d%%", msg, pct);
        g_status_err = 0;
    }
    if (g_model_loaded || pct < 0) ui_status_refresh();
}

/* ---- UTF-8 辅助：按显示宽度折行 ---- */
static int utf8_next_cp(const char *s, int len, int i, uint32_t *cp) {
    const unsigned char *u = (const unsigned char*)s;
    if (i >= len) return 0;
    unsigned c = u[i];
    if (c < 0x80) { *cp = c; return 1; }
    if ((c & 0xE0) == 0xC0 && i + 1 < len) {
        *cp = ((uint32_t)(c & 0x1F) << 6) | (u[i + 1] & 0x3F); return 2;
    }
    if ((c & 0xF0) == 0xE0 && i + 2 < len) {
        *cp = ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(u[i + 1] & 0x3F) << 6)
            | (u[i + 2] & 0x3F); return 3;
    }
    if ((c & 0xF8) == 0xF0 && i + 3 < len) {
        *cp = ((uint32_t)(c & 0x07) << 18) | ((uint32_t)(u[i + 1] & 0x3F) << 12)
            | ((uint32_t)(u[i + 2] & 0x3F) << 6) | (u[i + 3] & 0x3F); return 4;
    }
    *cp = '?';
    return 1;
}

static int cp_pixel_width(uint32_t cp) {
    int w = mui_font_width((int)cp);
    return w ? w : 8;
}

static void add_line(int role, const char *s, int len) {
    if (g_nlines >= MAX_SHOW_LINES) {
        /* 满了就丢弃最早一行，保留最新内容 */
        memmove(g_lines[0], g_lines[1], (size_t)(MAX_SHOW_LINES - 1) * LINE_MAX);
        memmove(g_line_role, g_line_role + 1, (size_t)(MAX_SHOW_LINES - 1));
        g_nlines = MAX_SHOW_LINES - 1;
    }
    if (len > LINE_MAX - 1) len = LINE_MAX - 1;
    memcpy(g_lines[g_nlines], s, (size_t)len);
    g_lines[g_nlines][len] = 0;
    g_line_role[g_nlines] = (uint8_t)role;
    g_nlines++;
}

static void wrap_turn(const struct chat_turn *t, int max_px, int body_role) {
    char cur[LINE_MAX];
    int clen = 0, cw = 0;
    int i = 0;
    /* 去掉首尾空白 */
    int end = t->len;
    while (i < end && (t->text[i] == '\r')) i++;
    while (end > i && (t->text[end - 1] == '\n' || t->text[end - 1] == '\r' ||
                       t->text[end - 1] == ' ')) end--;
    while (i < end) {
        uint32_t cp;
        int n = utf8_next_cp(t->text, end, i, &cp);
        if (!n) break;
        if (cp == '\n') {
            add_line(body_role, cur, clen);
            clen = 0; cw = 0; i += n;
            continue;
        }
        if (cp == '\r') { i += n; continue; }
        if (cp == '\t') cp = ' ';
        int w = cp_pixel_width(cp);
        /* 行缓冲放不下也必须换行，否则超出的字符会被丢弃：
         * 窗口最大化后 max_px 很大，仅按像素宽度换行会撑爆 cur[]。 */
        if ((cw + w > max_px || clen + n > LINE_MAX - 1) && clen > 0) {
            add_line(body_role, cur, clen);
            clen = 0; cw = 0;
        }
        if (n <= LINE_MAX - 1 - clen) {
            memcpy(cur + clen, t->text + i, (size_t)n);
            clen += n;
            cw += w;
        }
        i += n;
    }
    if (clen > 0 || t->len == 0) add_line(body_role, cur, clen);
}

static void layout_transcript(void) {
    g_nlines = 0;
    int max_px = g_root.w - 72;
    for (int i = 0; i < g_nturns; i++) {
        const struct chat_turn *t = &g_turns[i];
        const char *lbl = (t->role == 0) ? "You" :
                          (t->role == 1) ? "Copilot" : "Tools";
        add_line(2, lbl, (int)strlen(lbl));
        g_line_role[g_nlines - 1] = (uint8_t)(t->role == 0 ? 2 :
                                              t->role == 1 ? 3 : 4);
        if (t->len > 0) wrap_turn(t, max_px, t->role == 2 ? 5 : t->role);
        else if (t->role == 1 && g_busy && i == g_nturns - 1)
            add_line(1, "...", 3);
    }
}

/* ---- 绘制 ---- */
static void root_paint(struct mui_widget *w, struct mui_surface *s,
                       int ax, int ay) {
    (void)ay;
    int W = w->w;
    int H = w->h;
    mui_fill(s, ax, 0, W, H, MUI3_COL_BG);

    /* header */
    mui_fill(s, ax, 0, W, 64, MUI3_COL_LAYER);
    mui_fill(s, ax, 63, W, 1, MUI3_COL_DIVIDER);
    mui_draw_circle(s, ax + 32, 32, 18, 0x2B3A46);
    mui_draw_icon(s, ax + 22, 22, 20, MUI3_COL_ACCENT, MUI_ICON_STAR);
    mui_draw_text_2x(s, ax + 60, 12, "Copilot", MUI3_COL_TEXT, MUI3_COL_LAYER);
    mui_text(s, ax + 60, 38,
             g_remote_ok ? "HeliumOS Agent - Qwen2.5-Coder-7B (llama-server)"
                         : "HeliumOS Agent - SmolLM2-135M (local fallback)",
             MUI3_COL_TEXT3, MUI3_COL_LAYER);

    /* Tools 开关按钮 */
    int tl_x = W - 198, tl_y = 20, tl_w = 104, tl_h = 26;
    unsigned int tl_bg = (g_btn_hover == 3) ? MUI3_COL_CARD_HOVER : MUI3_COL_CARD;
    mui_draw_rrect(s, ax + tl_x, tl_y, tl_w, tl_h, 6, tl_bg);
    mui_text(s, ax + tl_x + 12, tl_y + 5,
             g_tools_on ? "Tools: ON" : "Tools: OFF",
             g_tools_on ? MUI3_COL_OK : MUI3_COL_TEXT3, tl_bg);

    /* Clear 按钮 */
    int cl_x = W - 86, cl_y = 20, cl_w = 66, cl_h = 26;
    unsigned int cl_bg = (g_btn_hover == 2) ? MUI3_COL_CARD_HOVER : MUI3_COL_CARD;
    mui_draw_rrect(s, ax + cl_x, cl_y, cl_w, cl_h, 6, cl_bg);
    mui_text(s, ax + cl_x + 13, cl_y + 5, "Clear", MUI3_COL_TEXT2, cl_bg);

    /* chat area */
    int chat_top = 68, chat_bot = H - 104;
    int line_h = 18;
    int max_lines = (chat_bot - chat_top) / line_h;
    layout_transcript();
    int start = g_nlines > max_lines ? g_nlines - max_lines : 0;
    int y = chat_top;
    for (int i = start; i < g_nlines; i++, y += line_h) {
        int role = g_line_role[i];
        if (role == 2) {
            mui_text(s, ax + 24, y, g_lines[i], MUI3_COL_ACCENT, MUI3_COL_BG);
        } else if (role == 3) {
            mui_text(s, ax + 24, y, g_lines[i], MUI3_COL_OK, MUI3_COL_BG);
        } else if (role == 4) {
            mui_text(s, ax + 24, y, g_lines[i], MUI3_COL_WARN, MUI3_COL_BG);
        } else {
            unsigned int col = (role == 1) ? MUI3_COL_TEXT : MUI3_COL_TEXT2;
            mui_draw_text_clip(s, ax + 40, y, W - 64, g_lines[i], col,
                               MUI3_COL_BG);
        }
    }
    if (g_nturns == 0) {
        mui_text(s, ax + 40, chat_top + 18,
                 "Hi! I'm Copilot, your AI agent. Ask me anything in English.",
                 MUI3_COL_TEXT3, MUI3_COL_BG);
        mui_text(s, ax + 40, chat_top + 42,
                 "I can run commands and read/write files on my own when needed.",
                 MUI3_COL_TEXT3, MUI3_COL_BG);
        mui_text(s, ax + 40, chat_top + 66,
                 "Tool outputs stay in context. Type /help for manual tool commands.",
                 MUI3_COL_TEXT3, MUI3_COL_BG);
    }

    /* status line */
    unsigned int st_col = status_color(g_status_err, g_busy);
    mui_draw_text_clip(s, ax + 24, H - 98, W - 48, g_status, st_col,
                       MUI3_COL_BG);

    /* input box */
    int in_x = 24, in_y = H - 76, in_w = (W - 106) - 10 - in_x, in_h = 36;
    unsigned int in_bg = MUI3_COL_INPUT;
    mui_draw_rframe(s, ax + in_x, in_y, in_w, in_h, MUI3_RADIUS_SM,
                    MUI3_COL_STROKE, in_bg);
    if (g_input_len > 0) {
        int tx = ax + in_x + 12;
        int ty = in_y + (in_h - 16) / 2;
        int inner_w = in_w - 24;
        int clen = g_input_cur;
        if (clen < 0) clen = 0;
        if (clen > g_input_len) clen = g_input_len;
        char pfx[MAX_QUESTION + 1];
        memcpy(pfx, g_input, (size_t)clen);
        pfx[clen] = 0;
        int cur_px = mui_text_width(pfx);
        int total_w = mui_text_width(g_input);
        int scroll = 0;
        if (cur_px > inner_w - 4) scroll = cur_px - (inner_w - 4);
        if (scroll < 0) scroll = 0;
        mui_clip_set_rect(s, tx, in_y + 2, tx + inner_w, in_y + in_h - 2);
        mui_fill(s, tx, ty, inner_w, 16, in_bg);
        mui_draw_text_clip(s, tx - scroll, ty, inner_w + scroll, g_input,
                           MUI3_COL_TEXT, in_bg);
        mui_clip_reset(s);
        int cxp = tx + cur_px - scroll;
        if (cxp < tx + inner_w - 2)
            mui_fill(s, cxp, ty, 2, 16, MUI3_COL_TEXT);
    } else {
        mui_text(s, ax + in_x + 12, in_y + (in_h - 16) / 2,
                 "Ask anything...  (Enter to send, arrows to move)",
                 MUI3_COL_TEXT3, in_bg);
    }

    /* Send button */
    int sb_x = W - 106, sb_w = 74;
    unsigned int sb_bg = g_busy ? 0x2C3A40 :
                         (g_btn_hover == 1 ? MUI3_COL_ACCENT_HOVER : MUI3_COL_ACCENT);
    unsigned int sb_fg = g_busy ? MUI3_COL_DISABLED : MUI3_COL_ACCENT_FG;
    mui_draw_rrect(s, ax + sb_x, in_y, sb_w, in_h, MUI3_RADIUS_SM, sb_bg);
    mui_text(s, ax + sb_x + 21, in_y + (in_h - 16) / 2, "Send", sb_fg, sb_bg);
}

/* ---- 生成回调 ---- */
static void ui_on_text(const char *bytes, int len, void *user) {
    (void)user;
    if (g_nturns <= 0) return;
    struct chat_turn *t = &g_turns[g_nturns - 1];
    int room = TURN_MAX - 1 - t->len;
    if (room > 0) {
        if (len > room) len = room;
        memcpy(t->text + t->len, bytes, (size_t)len);
        t->len += len;
        t->text[t->len] = 0;
    }
    g_need_paint = 1;
    ui_refresh();
}

static void ui_on_token(int token, int pos, void *user) {
    (void)token; (void)user;
    g_gen_tokens = pos + 1;
    snprintf(g_status, sizeof(g_status), "Generating... %d tokens", g_gen_tokens);
    g_status_err = 0;
}

/* ============================================================
 * 远程模型后端：HTTP 客户端 + JSON + Agent 工具循环
 * ============================================================ */

struct agent_msg {
    int role;                 /* 1=user 2=assistant 3=tool result */
    char text[HIST_MSG_MAX];
};

struct tool_call {
    char name[32];
    char arg1[TOOL_CMD_MAX + 1];   /* command 或 path */
    char arg2[TOOL_OUT_MAX];       /* write/append 内容 */
};

static struct agent_msg g_hist[HIST_MAX_MSGS];
static int g_nhist;
static char g_http_raw[REMOTE_HTTP_MAX];
static char g_remote_resp[REMOTE_HTTP_MAX];
static char g_remote_content[8192];
static char g_remote_tool_hist[HIST_MSG_MAX];
static struct tool_call g_tool_calls[REMOTE_TOOL_MAX];

static void hist_reset(void) { g_nhist = 0; }
static void hist_pop_last(void) { if (g_nhist > 0) g_nhist--; }
static void hist_add(int role, const char *text) {
    if (g_nhist >= HIST_MAX_MSGS) {
        memmove(&g_hist[0], &g_hist[1],
                (size_t)(HIST_MAX_MSGS - 1) * sizeof(g_hist[0]));
        g_nhist = HIST_MAX_MSGS - 1;
    }
    struct agent_msg *m = &g_hist[g_nhist++];
    m->role = role;
    int n = text ? (int)strlen(text) : 0;
    if (n > HIST_MSG_MAX - 1) n = HIST_MSG_MAX - 1;
    if (n > 0) memcpy(m->text, text, (size_t)n);
    m->text[n] = 0;
}

/* ---- 可增长字符串缓冲 ---- */
struct sbuf { char *p; int len, cap; };
static void sb_need(struct sbuf *b, int extra) {
    if (b->len + extra + 1 <= b->cap) return;
    int nc = b->cap ? b->cap * 2 : 1024;
    while (nc < b->len + extra + 1) nc *= 2;
    char *np = (char*)realloc(b->p, (size_t)nc);
    if (!np) return;
    b->p = np;
    b->cap = nc;
}
static void sb_putn(struct sbuf *b, const char *s, int n) {
    if (n <= 0) return;
    sb_need(b, n);
    if (b->len + n + 1 > b->cap) return;
    memcpy(b->p + b->len, s, (size_t)n);
    b->len += n;
    b->p[b->len] = 0;
}
static void sb_puts(struct sbuf *b, const char *s) {
    sb_putn(b, s, (int)strlen(s));
}
static void sb_putc(struct sbuf *b, char c) {
    sb_putn(b, &c, 1);
}
static void sb_json_str(struct sbuf *b, const char *s) {
    sb_putc(b, '"');
    for (const unsigned char *p = (const unsigned char*)s; *p; p++) {
        unsigned char c = *p;
        if (c == '"' || c == '\\') { sb_putc(b, '\\'); sb_putc(b, (char)c); }
        else if (c == '\n') sb_puts(b, "\\n");
        else if (c == '\r') sb_puts(b, "\\r");
        else if (c == '\t') sb_puts(b, "\\t");
        else if (c == '\b') sb_puts(b, "\\b");
        else if (c == '\f') sb_puts(b, "\\f");
        else if (c < 0x20) {
            char tmp[8];
            snprintf(tmp, sizeof(tmp), "\\u%04x", c);
            sb_puts(b, tmp);
        } else {
            sb_putc(b, (char)c);
        }
    }
    sb_putc(b, '"');
}

/* ---- 最小 JSON 解析（工具调用与响应 content 提取） ---- */
static int json_ws(const char *s, int n, int i) {
    while (i < n && (s[i] == ' ' || s[i] == '\t' ||
                     s[i] == '\r' || s[i] == '\n')) i++;
    return i;
}
static int json_hex4(const char *s, int n, int i) {
    if (i + 4 > n) return -1;
    int v = 0;
    for (int k = 0; k < 4; k++) {
        char c = s[i + k];
        v <<= 4;
        if (c >= '0' && c <= '9') v += c - '0';
        else if (c >= 'a' && c <= 'f') v += c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v += c - 'A' + 10;
        else return -1;
    }
    return v;
}
static int json_utf8(uint32_t cp, char *out, int cap) {
    if (cp < 0x80) {
        if (cap > 0) out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        if (cap > 1) {
            out[0] = (char)(0xC0 | (cp >> 6));
            out[1] = (char)(0x80 | (cp & 0x3F));
        }
        return 2;
    }
    if (cp < 0x10000) {
        if (cap > 2) {
            out[0] = (char)(0xE0 | (cp >> 12));
            out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[2] = (char)(0x80 | (cp & 0x3F));
        }
        return 3;
    }
    if (cap > 3) {
        out[0] = (char)(0xF0 | (cp >> 18));
        out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[3] = (char)(0x80 | (cp & 0x3F));
    }
    return 4;
}
static int json_parse_string(const char *s, int n, int *ip, char *out, int cap) {
    int i = json_ws(s, n, *ip);
    if (i >= n || s[i] != '"') return -1;
    i++;
    int o = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i++];
        if (c == '"') {
            if (out) {
                if (o > cap - 1) o = cap - 1;
                if (cap > 0) out[o] = 0;
            }
            *ip = i;
            return o;
        }
        if (c == '\\') {
            if (i >= n) return -1;
            char e = s[i++];
            if (e == 'n') c = '\n';
            else if (e == 'r') c = '\r';
            else if (e == 't') c = '\t';
            else if (e == 'b') c = '\b';
            else if (e == 'f') c = '\f';
            else if (e == '"' || e == '\\' || e == '/') c = (unsigned char)e;
            else if (e == 'u') {
                int v = json_hex4(s, n, i);
                if (v < 0) return -1;
                i += 4;
                if (v >= 0xD800 && v <= 0xDBFF && i + 6 <= n &&
                    s[i] == '\\' && s[i+1] == 'u') {
                    int v2 = json_hex4(s, n, i + 2);
                    if (v2 >= 0xDC00 && v2 <= 0xDFFF) {
                        v = 0x10000 + ((v - 0xD800) << 10) + (v2 - 0xDC00);
                        i += 6;
                    }
                }
                char ub[4];
                int un = json_utf8((uint32_t)v, ub, sizeof(ub));
                for (int k = 0; k < un; k++)
                    if (out && o < cap - 1) out[o++] = ub[k];
                continue;
            } else {
                c = (unsigned char)e;
            }
        }
        if (out && o < cap - 1) out[o++] = (char)c;
    }
    return -1;
}
static int json_skip_value(const char *s, int n, int i) {
    i = json_ws(s, n, i);
    if (i >= n) return -1;
    char c = s[i];
    if (c == '"') {
        int p = i;
        return json_parse_string(s, n, &p, NULL, 0) < 0 ? -1 : p;
    }
    if (c == '{') {
        i++;
        for (;;) {
            i = json_ws(s, n, i);
            if (i >= n) return -1;
            if (s[i] == '}') return i + 1;
            int p = i;
            if (json_parse_string(s, n, &p, NULL, 0) < 0) return -1;
            i = json_ws(s, n, p);
            if (i >= n || s[i] != ':') return -1;
            i = json_skip_value(s, n, i + 1);
            if (i < 0) return -1;
            i = json_ws(s, n, i);
            if (i >= n) return -1;
            if (s[i] == ',') { i++; continue; }
            if (s[i] == '}') return i + 1;
            return -1;
        }
    }
    if (c == '[') {
        i++;
        for (;;) {
            i = json_ws(s, n, i);
            if (i >= n) return -1;
            if (s[i] == ']') return i + 1;
            i = json_skip_value(s, n, i);
            if (i < 0) return -1;
            i = json_ws(s, n, i);
            if (i >= n) return -1;
            if (s[i] == ',') { i++; continue; }
            if (s[i] == ']') return i + 1;
            return -1;
        }
    }
    while (i < n && s[i] != ',' && s[i] != '}' && s[i] != ']' &&
           s[i] != ' ' && s[i] != '\t' && s[i] != '\r' && s[i] != '\n') i++;
    return i;
}
static void call_set_arg(struct tool_call *c, const char *key, const char *val) {
    if (tool_ci_eq(key, "command") || tool_ci_eq(key, "cmd")) {
        snprintf(c->arg1, sizeof(c->arg1), "%s", val);
    } else if (tool_ci_eq(key, "path") || tool_ci_eq(key, "file") ||
               tool_ci_eq(key, "filename") || tool_ci_eq(key, "filepath")) {
        snprintf(c->arg1, sizeof(c->arg1), "%s", val);
    } else if (tool_ci_eq(key, "content") || tool_ci_eq(key, "text") ||
               tool_ci_eq(key, "data") || tool_ci_eq(key, "body")) {
        snprintf(c->arg2, sizeof(c->arg2), "%s", val);
    }
}
static int json_parse_args_object(const char *s, int n, int *ip, struct tool_call *c) {
    int i = json_ws(s, n, *ip);
    if (i >= n || s[i] != '{') return -1;
    i++;
    char key[64], val[TOOL_OUT_MAX];
    for (;;) {
        i = json_ws(s, n, i);
        if (i >= n) return -1;
        if (s[i] == '}') { *ip = i + 1; return 0; }
        int p = i;
        if (json_parse_string(s, n, &p, key, sizeof(key)) < 0) return -1;
        i = json_ws(s, n, p);
        if (i >= n || s[i] != ':') return -1;
        i = json_ws(s, n, i + 1);
        if (i < n && s[i] == '"') {
            int q = i;
            if (json_parse_string(s, n, &q, val, sizeof(val)) < 0) return -1;
            call_set_arg(c, key, val);
            i = q;
        } else {
            int q = json_skip_value(s, n, i);
            if (q < 0) return -1;
            i = q;
        }
        i = json_ws(s, n, i);
        if (i >= n) return -1;
        if (s[i] == ',') { i++; continue; }
        if (s[i] == '}') { *ip = i + 1; return 0; }
        return -1;
    }
}
static int json_parse_call_object(const char *s, int n, int *ip, struct tool_call *c) {
    int i = json_ws(s, n, *ip);
    if (i >= n || s[i] != '{') return -1;
    i++;
    char key[64], val[TOOL_OUT_MAX];
    for (;;) {
        i = json_ws(s, n, i);
        if (i >= n) return -1;
        if (s[i] == '}') { *ip = i + 1; return c->name[0] ? 0 : -1; }
        int p = i;
        if (json_parse_string(s, n, &p, key, sizeof(key)) < 0) return -1;
        i = json_ws(s, n, p);
        if (i >= n || s[i] != ':') return -1;
        i = json_ws(s, n, i + 1);
        if (tool_ci_eq(key, "name") || tool_ci_eq(key, "tool") ||
            tool_ci_eq(key, "tool_name")) {
            if (i < n && s[i] == '"') {
                int q = i;
                if (json_parse_string(s, n, &q, c->name, sizeof(c->name)) < 0) return -1;
                i = q;
            } else {
                int q = json_skip_value(s, n, i);
                if (q < 0) return -1;
                i = q;
            }
        } else if (tool_ci_eq(key, "arguments") || tool_ci_eq(key, "args") ||
                   tool_ci_eq(key, "parameters") || tool_ci_eq(key, "input")) {
            if (i < n && s[i] == '{') {
                int q = i;
                if (json_parse_args_object(s, n, &q, c) < 0) return -1;
                i = q;
            } else if (i < n && s[i] == '"') {
                int q = i;
                if (json_parse_string(s, n, &q, val, sizeof(val)) < 0) return -1;
                int vp = 0;
                json_parse_args_object(val, (int)strlen(val), &vp, c);
                i = q;
            } else {
                int q = json_skip_value(s, n, i);
                if (q < 0) return -1;
                i = q;
            }
        } else {
            int q = json_skip_value(s, n, i);
            if (q < 0) return -1;
            i = q;
        }
        i = json_ws(s, n, i);
        if (i >= n) return -1;
        if (s[i] == ',') { i++; continue; }
        if (s[i] == '}') { *ip = i + 1; return c->name[0] ? 0 : -1; }
        return -1;
    }
}
static int json_parse_calls(const char *s, int n, struct tool_call *calls, int max) {
    int i = json_ws(s, n, 0);
    int nc = 0;
    if (i < n && s[i] == '[') {
        i++;
        for (;;) {
            i = json_ws(s, n, i);
            if (i >= n) return -1;
            if (s[i] == ']') return nc;
            if (s[i] == ',') { i++; continue; }
            if (s[i] == '{' && nc < max) {
                memset(&calls[nc], 0, sizeof(calls[nc]));
                if (json_parse_call_object(s, n, &i, &calls[nc]) == 0) {
                    nc++;
                } else {
                    int q = json_skip_value(s, n, i);
                    if (q < 0) return -1;
                    i = q;
                }
            } else {
                int q = json_skip_value(s, n, i);
                if (q < 0) return -1;
                i = q;
            }
        }
    }
    if (i < n && s[i] == '{') {
        memset(&calls[0], 0, sizeof(calls[0]));
        if (json_parse_call_object(s, n, &i, &calls[0]) == 0) return 1;
    }
    return -1;
}

/* 从模型输出中解析工具调用：```tool JSON 块 / 裸 JSON / 旧式动作行 */
static int parse_tool_calls(const char *text, int len, struct tool_call *calls, int max) {
    for (int i = 0; i + 3 < len; i++) {
        if (text[i] == '`' && text[i+1] == '`' && text[i+2] == '`') {
            int p = i + 3;
            while (p < len && text[p] != '\n') p++;
            if (p < len) p++;
            int start = p, end = -1;
            for (int q = start; q + 3 <= len; q++) {
                if (text[q] == '`' && text[q+1] == '`' && text[q+2] == '`') {
                    end = q;
                    break;
                }
            }
            if (end < 0) end = len;
            int nc = json_parse_calls(text + start, end - start, calls, max);
            if (nc > 0) return nc;
            i = end;
        }
    }
    for (int i = 0; i < len; i++) {
        if (text[i] == '[' || text[i] == '{') {
            int nc = json_parse_calls(text + i, len - i, calls, max);
            if (nc > 0) return nc;
        }
    }
    /* 旧式动作行兼容：RUN: / READ: / LIST: / DELETE: / WRITE: / APPEND: */
    int nc = 0;
    int i = 0;
    while (i < len && nc < max) {
        int ls = i;
        while (i < len && text[i] != '\n') i++;
        int le = i;
        if (i < len) i++;
        while (ls < le && (text[ls] == ' ' || text[ls] == '\t' || text[ls] == '\r' ||
                           text[ls] == '*' || text[ls] == '-' || text[ls] == '`')) ls++;
        while (le > ls && (text[le-1] == '\r' || text[le-1] == ' ' || text[le-1] == '\t')) le--;
        int ll = le - ls;
        if (ll <= 4) continue;
        const char *line = text + ls;
        const char *name = NULL, *arg = NULL;
        if (tool_ci_starts(line, ll, "RUN:"))          { name = "run_command"; arg = line + 4; }
        else if (tool_ci_starts(line, ll, "READ:"))    { name = "read_file"; arg = line + 5; }
        else if (tool_ci_starts(line, ll, "LIST:"))    { name = "list_dir"; arg = line + 5; }
        else if (tool_ci_starts(line, ll, "DELETE:"))  { name = "delete_file"; arg = line + 7; }
        else if (tool_ci_starts(line, ll, "WRITE:"))   { name = "write_file"; arg = line + 6; }
        else if (tool_ci_starts(line, ll, "APPEND:"))  { name = "append_file"; arg = line + 7; }
        if (!name) continue;
        while (*arg == ' ' || *arg == '\t') arg++;
        int alen = ll - (int)(arg - line);
        if (alen <= 0) continue;
        struct tool_call *c = &calls[nc];
        memset(c, 0, sizeof(*c));
        snprintf(c->name, sizeof(c->name), "%s", name);
        if (alen > TOOL_CMD_MAX) alen = TOOL_CMD_MAX;
        memcpy(c->arg1, arg, (size_t)alen);
        c->arg1[alen] = 0;
        if (tool_ci_eq(name, "write_file") || tool_ci_eq(name, "append_file")) {
            int clen = 0;
            while (i < len && clen < (int)sizeof(c->arg2) - 1) {
                int cs = i;
                while (i < len && text[i] != '\n') i++;
                int ce = i;
                if (i < len) i++;
                if (ce > cs && text[ce-1] == '\r') ce--;
                int ts = cs, te = ce;
                while (ts < te && (text[ts] == ' ' || text[ts] == '\t')) ts++;
                while (te > ts && (text[te-1] == ' ' || text[te-1] == '\t')) te--;
                if (te - ts == 3 && tool_ci_starts(text + ts, 3, "END")) break;
                if (clen > 0) c->arg2[clen++] = '\n';
                int take = ce - cs;
                if (take > (int)sizeof(c->arg2) - 1 - clen)
                    take = (int)sizeof(c->arg2) - 1 - clen;
                if (take > 0) {
                    memcpy(c->arg2 + clen, text + cs, (size_t)take);
                    clen += take;
                }
            }
            c->arg2[clen] = 0;
        }
        nc++;
    }
    return nc;
}

static int execute_tool_call(const struct tool_call *c, char *out, int cap) {
    out[0] = 0;
    const char *n = c->name;
    if (tool_ci_eq(n, "run_command") || tool_ci_eq(n, "run") ||
        tool_ci_eq(n, "exec") || tool_ci_eq(n, "execute") ||
        tool_ci_eq(n, "shell") || tool_ci_eq(n, "bash")) {
        if (!c->arg1[0]) return snprintf(out, (size_t)cap, "missing command");
        return tool_run_cmd(c->arg1, out, cap);
    }
    if (tool_ci_eq(n, "read_file") || tool_ci_eq(n, "read") ||
        tool_ci_eq(n, "cat") || tool_ci_eq(n, "view_file")) {
        if (!c->arg1[0]) return snprintf(out, (size_t)cap, "missing path");
        return tool_read_file(c->arg1, out, cap);
    }
    if (tool_ci_eq(n, "list_dir") || tool_ci_eq(n, "list") ||
        tool_ci_eq(n, "ls") || tool_ci_eq(n, "dir") ||
        tool_ci_eq(n, "list_files")) {
        if (!c->arg1[0]) return snprintf(out, (size_t)cap, "missing path");
        return tool_list_dir(c->arg1, out, cap);
    }
    if (tool_ci_eq(n, "delete_file") || tool_ci_eq(n, "delete") ||
        tool_ci_eq(n, "del") || tool_ci_eq(n, "remove") ||
        tool_ci_eq(n, "rm") || tool_ci_eq(n, "unlink")) {
        if (!c->arg1[0]) return snprintf(out, (size_t)cap, "missing path");
        char pbuf[TOOL_PATH_MAX + 1];
        int rc = fs_unlink(tool_norm_path(c->arg1, pbuf, sizeof(pbuf)));
        if (rc == 0) return snprintf(out, (size_t)cap, "deleted %s", c->arg1);
        return snprintf(out, (size_t)cap, "delete failed (%d)", rc);
    }
    if (tool_ci_eq(n, "write_file") || tool_ci_eq(n, "write") ||
        tool_ci_eq(n, "create_file") || tool_ci_eq(n, "append_file") ||
        tool_ci_eq(n, "append")) {
        int append = (tool_ci_eq(n, "append_file") || tool_ci_eq(n, "append"));
        if (!c->arg1[0]) return snprintf(out, (size_t)cap, "missing path");
        int len = (int)strlen(c->arg2);
        int rc = tool_write_file(c->arg1, c->arg2, len, append);
        if (rc == 0)
            return snprintf(out, (size_t)cap, "%s %d bytes to %s",
                            append ? "appended" : "wrote", len, c->arg1);
        return snprintf(out, (size_t)cap, "write failed (%d)", rc);
    }
    if (tool_ci_eq(n, "mkdir") || tool_ci_eq(n, "make_dir") ||
        tool_ci_eq(n, "create_dir")) {
        if (!c->arg1[0]) return snprintf(out, (size_t)cap, "missing path");
        char pbuf[TOOL_PATH_MAX + 1];
        int rc = fs_mkdir(tool_norm_path(c->arg1, pbuf, sizeof(pbuf)));
        if (rc == 0) return snprintf(out, (size_t)cap, "created directory %s", c->arg1);
        return snprintf(out, (size_t)cap, "mkdir failed (%d)", rc);
    }
    return snprintf(out, (size_t)cap, "unknown tool '%s'", c->name);
}

/* ---- 极简 HTTP/1.1 客户端（连接宿主机 llama-server） ---- */
static int remote_http(const char *method, const char *path,
                       const char *body, int blen,
                       char *resp, int rcap, int timeout_ms) {
    uint32_t ip = inet_addr(REMOTE_IP);
    if (ip == 0) return -1;
    int ports[2] = { REMOTE_PORT_A, REMOTE_PORT_B };
    int s = -1, port = 0;
    static int lport = 43220;
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_addr = ip;
    for (int pi = 0; pi < 2 && s < 0; pi++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) continue;
        struct sockaddr_in local;
        memset(&local, 0, sizeof(local));
        local.sin_family = AF_INET;
        int bound = 0;
        for (int t = 0; t < 8; t++) {
            int lp = lport++;
            if (lport > 43999) lport = 43220;
            local.sin_port = htons((unsigned short)lp);
            if (bind(fd, (struct sockaddr*)&local, sizeof(local)) == 0) {
                bound = 1;
                break;
            }
        }
        if (!bound) { sockclose(fd); continue; }
        port = ports[pi];
        dst.sin_port = htons((unsigned short)port);
        if (connect(fd, (struct sockaddr*)&dst, sizeof(dst)) == 0)
            s = fd;
        else
            sockclose(fd);
    }
    if (s < 0) return -1;

    char hdr[512];
    int hlen;
    if (blen > 0) {
        hlen = snprintf(hdr, sizeof(hdr),
            "%s %s HTTP/1.1\r\nHost: %s:%d\r\nContent-Type: application/json\r\n"
            "Content-Length: %d\r\nConnection: close\r\n\r\n",
            method, path, REMOTE_IP, port, blen);
    } else {
        hlen = snprintf(hdr, sizeof(hdr),
            "%s %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n\r\n",
            method, path, REMOTE_IP, port);
    }
    int off = 0;
    int send_wait = 0;
    while (off < hlen) {
        int chunk = hlen - off;
        if (chunk > 1400) chunk = 1400;   /* 内核单次 TCP sendto 上限 1472 */
        int n = sendto(s, hdr + off, (unsigned int)chunk,
                       (struct sockaddr*)&dst, sizeof(dst));
        if (n > 0) { off += n; send_wait = 0; continue; }
        if (n == EAGAIN && send_wait < 5000) {
            sys_sleep_ms(5);
            send_wait += 5;
            continue;
        }
        sockclose(s);
        return -2;
    }
    off = 0;
    send_wait = 0;
    while (off < blen) {
        int chunk = blen - off;
        if (chunk > 1400) chunk = 1400;   /* 内核单次 TCP sendto 上限 1472 */
        int n = sendto(s, body + off, (unsigned int)chunk,
                       (struct sockaddr*)&dst, sizeof(dst));
        if (n > 0) { off += n; send_wait = 0; continue; }
        if (n == EAGAIN && send_wait < 5000) {
            sys_sleep_ms(5);
            send_wait += 5;
            continue;
        }
        sockclose(s);
        return -2;
    }

    int total = 0, idle = 0;
    int hdr_end = -1, content_len = -1, chunked = 0;
    for (;;) {
        if (total >= REMOTE_HTTP_MAX - 1) break;
        int n = recvfrom(s, g_http_raw + total,
                         (unsigned int)(REMOTE_HTTP_MAX - 1 - total), NULL, NULL);
        if (n > 0) {
            total += n;
            g_http_raw[total] = 0;
            idle = 0;
            if (hdr_end < 0) {
                for (int k = 0; k + 3 < total; k++) {
                    if (g_http_raw[k] == '\r' && g_http_raw[k+1] == '\n' &&
                        g_http_raw[k+2] == '\r' && g_http_raw[k+3] == '\n') {
                        hdr_end = k + 4;
                        break;
                    }
                }
                if (hdr_end > 0) {
                    for (int k = 0; k + 15 < hdr_end; k++) {
                        if (tool_ci_starts(g_http_raw + k, hdr_end - k,
                                           "Content-Length:")) {
                            int v = 0, j = k + 15;
                            while (j < hdr_end &&
                                   (g_http_raw[j] == ' ' || g_http_raw[j] == '\t')) j++;
                            while (j < hdr_end && g_http_raw[j] >= '0' &&
                                   g_http_raw[j] <= '9') {
                                v = v * 10 + (g_http_raw[j] - '0');
                                j++;
                            }
                            content_len = v;
                            break;
                        }
                    }
                    for (int k = 0; k + 18 < hdr_end; k++) {
                        if (tool_ci_starts(g_http_raw + k, hdr_end - k,
                                           "Transfer-Encoding:") &&
                            tool_ci_starts(g_http_raw + k + 18,
                                           hdr_end - k - 18, " chunked")) {
                            chunked = 1;
                            break;
                        }
                    }
                }
            }
            if (hdr_end > 0 && content_len >= 0 &&
                total >= hdr_end + content_len) break;
        } else if (n == 0) {
            break;
        } else if (n == EAGAIN) {
            sys_sleep_ms(10);
            idle += 10;
            if (idle >= timeout_ms) break;
            if ((idle % 200) == 0) ui_refresh();
        } else {
            break;
        }
    }
    sockclose(s);
    if (total <= 0) return -2;
    g_http_raw[total] = 0;
    if (hdr_end < 0) return -3;
    int status = 0;
    for (int k = 0; k < hdr_end && k < 16; k++) {
        if (g_http_raw[k] == ' ') {
            int j = k + 1;
            while (j < hdr_end && g_http_raw[j] >= '0' && g_http_raw[j] <= '9') {
                status = status * 10 + (g_http_raw[j] - '0');
                j++;
            }
            break;
        }
    }
    const char *bodyp = g_http_raw + hdr_end;
    int body_len = total - hdr_end;
    int out_len = 0;
    if (chunked) {
        int i = 0;
        while (i < body_len && out_len < rcap - 1) {
            int sz = 0, digits = 0;
            while (i < body_len) {
                char c = bodyp[i];
                int v = -1;
                if (c >= '0' && c <= '9') v = c - '0';
                else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
                else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
                if (v < 0) break;
                sz = sz * 16 + v;
                digits++;
                i++;
            }
            if (!digits || sz <= 0) break;
            while (i < body_len && bodyp[i] != '\n') i++;
            if (i < body_len) i++;
            if (sz > body_len - i) sz = body_len - i;
            int take = sz;
            if (take > rcap - 1 - out_len) take = rcap - 1 - out_len;
            memcpy(resp + out_len, bodyp + i, (size_t)take);
            out_len += take;
            i += sz;
            while (i < body_len && (bodyp[i] == '\r' || bodyp[i] == '\n')) i++;
        }
    } else {
        out_len = body_len;
        if (out_len > rcap - 1) out_len = rcap - 1;
        if (out_len > 0) memcpy(resp, bodyp, (size_t)out_len);
    }
    resp[out_len] = 0;
    if (status != 200) return -4;
    return out_len;
}

static int remote_probe(void) {
    int r = remote_http("GET", REMOTE_HEALTH_PATH, NULL, 0,
                        g_remote_resp, REMOTE_HTTP_MAX, 1500);
    return (r > 0 && strstr(g_remote_resp, "\"ok\"") != NULL);
}

static int remote_build_request(struct sbuf *b) {
    sb_puts(b, "{\"model\":\"" REMOTE_MODEL_NAME "\",\"max_tokens\":");
    char num[16];
    snprintf(num, sizeof(num), "%d", REMOTE_MAX_TOKENS);
    sb_puts(b, num);
    sb_puts(b, ",\"temperature\":0.2,\"stream\":false,\"messages\":[{\"role\":\"system\",\"content\":");
    sb_json_str(b, REMOTE_SYS_PROMPT);
    sb_puts(b, "}");
    int budget = 11000;
    int start = g_nhist;
    int used = 0;
    for (int i = g_nhist - 1; i >= 0; i--) {
        int l = (int)strlen(g_hist[i].text) + 64;
        if (used + l > budget && start < g_nhist) break;
        used += l;
        start = i;
    }
    for (int i = start; i < g_nhist; i++) {
        sb_puts(b, ",{\"role\":\"");
        if (g_hist[i].role == 2) sb_puts(b, "assistant");
        else sb_puts(b, "user");
        sb_puts(b, "\",\"content\":");
        sb_json_str(b, g_hist[i].text);
        sb_puts(b, "}");
    }
    sb_puts(b, "]}");
    return b->len;
}

static int remote_parse_content(const char *json, char *out, int cap) {
    out[0] = 0;
    const char *m = strstr(json, "\"message\"");
    if (!m) m = json;
    const char *c = strstr(m, "\"content\"");
    if (!c) {
        const char *e = strstr(json, "\"error\"");
        if (e) {
            const char *msg = strstr(e, "\"message\"");
            if (msg) {
                const char *q = strchr(msg + 9, '"');
                if (q) {
                    int pos = (int)(q - json);
                    int len = (int)strlen(json);
                    int r = json_parse_string(json, len, &pos, out, cap);
                    if (r >= 0) return r;
                }
            }
        }
        return -1;
    }
    int len = (int)strlen(json);
    int pos = (int)(c - json) + 9;
    pos = json_ws(json, len, pos);
    if (pos >= len || json[pos] != ':') return -1;
    pos = json_ws(json, len, pos + 1);
    if (pos < len && json[pos] == 'n') {
        out[0] = 0;
        return 0;
    }
    if (pos >= len || json[pos] != '"') return -1;
    return json_parse_string(json, len, &pos, out, cap);
}

/* 返回 0 成功，-1 表示远程不可用/失败（调用方回退本地模型） */
static int remote_agent_loop(const char *question) {
    int hist_start = g_nhist;
    hist_add(1, question);
    static char res[TOOL_OUT_MAX + 64];
    static char display[TOOL_OUT_MAX + 256];

    for (int round = 0; round < AGENT_MAX_ROUNDS; round++) {
        snprintf(g_status, sizeof(g_status),
                 round == 0 ? "Thinking... (Qwen2.5-Coder-7B)"
                            : "Using tool results...");
        g_status_err = 0;
        ui_status_refresh();

        struct sbuf req = {0};
        remote_build_request(&req);
        int r = remote_http("POST", REMOTE_CHAT_PATH, req.p, req.len,
                            g_remote_resp, REMOTE_HTTP_MAX, 120000);
        free(req.p);
        if (r < 0) {
            g_nhist = hist_start;
            snprintf(g_status, sizeof(g_status),
                     "Remote model unavailable (%d) - local fallback", r);
            g_status_err = 1;
            return -1;
        }
        int clen = remote_parse_content(g_remote_resp, g_remote_content,
                                        sizeof(g_remote_content));
        if (clen < 0) {
            g_nhist = hist_start;
            snprintf(g_status, sizeof(g_status),
                     "Remote model response parse failed");
            g_status_err = 1;
            return -1;
        }
        int nc = parse_tool_calls(g_remote_content, clen,
                                  g_tool_calls, REMOTE_TOOL_MAX);
        if (nc > 0) {
            /* 模型决定调用工具：记录 assistant 工具调用，执行并回填上下文 */
            hist_add(2, g_remote_content);
            struct chat_turn *tt = push_turn(2);
            int htot = 0;
            g_remote_tool_hist[0] = 0;
            tool_printf(g_remote_tool_hist, sizeof(g_remote_tool_hist), &htot,
                        "[Tool results]\n");
            for (int k = 0; k < nc; k++) {
                struct tool_call *c = &g_tool_calls[k];
                if (!g_tools_on) {
                    snprintf(res, sizeof(res),
                             "Tools are disabled - click the Tools button to enable.");
                } else {
                    execute_tool_call(c, res, sizeof(res));
                }
                int dtot = 0;
                display[0] = 0;
                if (c->arg1[0])
                    tool_printf(display, sizeof(display), &dtot,
                                "$ %s %s\n", c->name, c->arg1);
                else
                    tool_printf(display, sizeof(display), &dtot,
                                "$ %s\n", c->name);
                tool_printf(display, sizeof(display), &dtot, "%s\n", res);
                turn_append(tt, display, dtot);
                tool_printf(g_remote_tool_hist, sizeof(g_remote_tool_hist), &htot,
                            "Tool %s", c->name);
                if (c->arg1[0])
                    tool_printf(g_remote_tool_hist, sizeof(g_remote_tool_hist),
                                &htot, " (%s)", c->arg1);
                tool_printf(g_remote_tool_hist, sizeof(g_remote_tool_hist), &htot,
                            ":\n%s\n", res);
            }
            hist_add(3, g_remote_tool_hist);
            g_need_paint = 1;
            ui_refresh();
            continue;
        }
        /* 最终回答 */
        hist_add(2, g_remote_content);
        struct chat_turn *at = push_turn(1);
        turn_append(at, g_remote_content, clen);
        snprintf(g_status, sizeof(g_status),
                 "Ready - Qwen2.5-Coder-7B - remote agent");
        g_status_err = 0;
        g_need_paint = 1;
        ui_refresh();
        return 0;
    }
    struct chat_turn *at = push_turn(1);
    const char *msg = "(agent stopped: too many tool rounds)";
    turn_append(at, msg, (int)strlen(msg));
    return 0;
}

static void run_ask(void) {
    if (g_busy || g_input_len <= 0) return;
    char question[MAX_QUESTION + 1];
    memcpy(question, g_input, (size_t)g_input_len);
    question[g_input_len] = 0;
    g_input_len = 0;
    g_input[0] = 0;
    g_input_cur = 0;
    g_input_esc = 0;

    int is_cmd = (question[0] == '/' || question[0] == '!');
    struct chat_turn *ut = push_turn(0);
    turn_append(ut, question, (int)strlen(question));

    /* 手动工具命令（/run /read /write ...）仍保留作为快捷方式 */
    if (is_cmd) {
        run_user_command(question);
        ui_refresh();
        return;
    }

    g_busy = 1;
    g_gen_tokens = 0;
    snprintf(g_status, sizeof(g_status), "Thinking...");
    g_status_err = 0;
    ui_refresh();

    /* 1) 优先使用宿主机 llama-server（Qwen2.5-Coder-7B 等）自主 Agent 循环：
     *    模型自由决定调用工具，工具结果回填上下文后继续推理。 */
    int done = 0;
    if (remote_agent_loop(question) == 0) {
        g_remote_ok = 1;
        done = 1;
    } else {
        g_remote_ok = 0;
    }

    /* 2) 远程不可用：回退到内置 SmolLM2 本地推理 */
    if (!done) {
        if (!g_model_ok) {
            snprintf(g_status, sizeof(g_status), "Loading local fallback model...");
            g_status_err = 0;
            ui_refresh();
            if (model_load(MODEL_PATH) == 0)
                g_model_ok = 1;
            else
                g_model_ok = 0;
        }
        if (!g_model_ok) {
            struct chat_turn *at = push_turn(1);
            const char *err =
                "Remote model unavailable and local fallback failed to load. "
                "Start llama-server on host (A:\\llama\\vulkan.bat server).";
            turn_append(at, err, (int)strlen(err));
            snprintf(g_status, sizeof(g_status), "Model not ready");
            g_status_err = 1;
            g_busy = 0;
            ui_refresh();
            return;
        }

        hist_add(1, question);
        struct chat_turn *at = push_turn(1);
        struct gen_cb cb;
        cb.on_text = ui_on_text;
        cb.on_token = ui_on_token;
        cb.user = NULL;
        snprintf(g_status, sizeof(g_status), "Thinking... (local SmolLM2)");
        g_status_err = 0;
        int n = copilot_generate(question, &cb, KV_PATH, 1);
        if (n < 0) {
            snprintf(g_status, sizeof(g_status), "Generation failed");
            g_status_err = 1;
        } else {
            snprintf(g_status, sizeof(g_status),
                     "Ready - %d tokens - local fallback", n);
            g_status_err = 0;
        }
        hist_add(2, at->text);

        if (n > 0 && g_tools_on && at->len > 0) {
            static char act_out[TOOL_OUT_MAX + 64];
            snprintf(g_status, sizeof(g_status), "Running tools...");
            ui_refresh();
            int na = run_model_actions(at->text, at->len, act_out, sizeof(act_out));
            if (na > 0) {
                struct chat_turn *tt = push_turn(2);
                turn_append(tt, act_out, (int)strlen(act_out));
                hist_add(3, act_out);
                /* 工具结果回填上下文后再生成一次 */
                char fq[MAX_QUESTION + 1];
                snprintf(fq, sizeof(fq),
                         "Tool output: %.90s\nUser: %.40s\nAnswer:",
                         act_out, question);
                struct chat_turn *at2 = push_turn(1);
                snprintf(g_status, sizeof(g_status),
                         "Thinking... (using tool result)");
                g_status_err = 0;
                ui_refresh();
                int n2 = copilot_generate(fq, &cb, KV_PATH, 1);
                if (n2 >= 0) hist_add(2, at2->text);
                snprintf(g_status, sizeof(g_status),
                         "Ready - %d tool action(s) - local fallback", na);
                g_status_err = 0;
            } else {
                snprintf(g_status, sizeof(g_status),
                         "Ready - %d tokens - local fallback", n);
                g_status_err = 0;
            }
        }
    }
    g_busy = 0;
    ui_refresh();
}

/* ---- 输入事件 ---- */
static void root_key(struct mui_widget *w, int key) {
    (void)w;
    if (g_busy) return;
    /* 方向键是 ESC [ A/B/C/D 序列（WM 逐字节派发），先解析转义序列 */
    if (g_input_esc == 1) {
        g_input_esc = (key == '[') ? 2 : 0;
        return;
    }
    if (g_input_esc == 2) {
        if (key == 'A') {                    /* 上：光标移到行首 */
            g_input_cur = 0;
            g_need_paint = 1;
            g_input_esc = 0;
            return;
        }
        if (key == 'B') {                    /* 下：光标移到行尾 */
            g_input_cur = g_input_len;
            g_need_paint = 1;
            g_input_esc = 0;
            return;
        }
        if (key == 'C') {                    /* 右 */
            if (g_input_cur < g_input_len) g_input_cur++;
            g_need_paint = 1;
            g_input_esc = 0;
            return;
        }
        if (key == 'D') {                    /* 左 */
            if (g_input_cur > 0) g_input_cur--;
            g_need_paint = 1;
            g_input_esc = 0;
            return;
        }
        if (key == 'H') {
            g_input_cur = 0;
            g_need_paint = 1;
            g_input_esc = 0;
            return;
        }
        if (key == 'F') {
            g_input_cur = g_input_len;
            g_need_paint = 1;
            g_input_esc = 0;
            return;
        }
        if (key == '3') {                    /* Delete: ESC [ 3 ~ */
            g_input_esc = 3;
            return;
        }
        g_input_esc = 0;
        return;
    }
    if (g_input_esc == 3) {
        if (key == '~' && g_input_cur < g_input_len) {
            memmove(g_input + g_input_cur, g_input + g_input_cur + 1,
                    (size_t)(g_input_len - g_input_cur));
            g_input_len--;
            g_need_paint = 1;
        }
        g_input_esc = 0;
        return;
    }
    if (key == 27) {
        g_input_esc = 1;
        return;
    }
    if (key == '\r' || key == '\n') {
        run_ask();
        return;
    }
    if (key == '\b' || key == 127) {
        if (g_input_cur > 0) {
            memmove(g_input + g_input_cur - 1, g_input + g_input_cur,
                    (size_t)(g_input_len - g_input_cur + 1));
            g_input_len--;
            g_input_cur--;
            g_need_paint = 1;
        }
        return;
    }
    if (key >= 32 && key < 127 && g_input_len < MAX_QUESTION) {
        memmove(g_input + g_input_cur + 1, g_input + g_input_cur,
                (size_t)(g_input_len - g_input_cur + 1));
        g_input[g_input_cur] = (char)key;
        g_input_len++;
        g_input_cur++;
        g_need_paint = 1;
    }
}

static void clear_chat(void) {
    if (g_busy) return;
    g_nturns = 0;
    hist_reset();
    g_input_len = 0;
    g_input_cur = 0;
    g_input_esc = 0;
    g_input[0] = 0;
    snprintf(g_status, sizeof(g_status), "Chat cleared");
    g_status_err = 0;
    ui_refresh();
}

static void root_mouse_move(struct mui_widget *w, int x, int y) {
    (void)w;
    int sb_x = g_root.w - 106, sb_y = g_root.h - 76;
    int cb_x = g_root.w - 86;
    int tl_x = g_root.w - 198;
    int h = 0;
    if (x >= sb_x && x < sb_x + 74 &&
        y >= sb_y && y < sb_y + 36)
        h = 1;
    if (x >= cb_x && x < cb_x + 66 &&
        y >= 20 && y < 20 + 26)
        h = 2;
    if (x >= tl_x && x < tl_x + 104 &&
        y >= 20 && y < 20 + 26)
        h = 3;
    if (h != g_btn_hover) {
        g_btn_hover = h;
        g_need_paint = 1;
    }
}

static void root_mouse_down(struct mui_widget *w, int x, int y, int btn) {
    (void)w;
    if (!(btn & 1)) return;
    int sb_x = g_root.w - 106, sb_y = g_root.h - 76;
    int cb_x = g_root.w - 86;
    int tl_x = g_root.w - 198;
    if (x >= sb_x && x < sb_x + 74 &&
        y >= sb_y && y < sb_y + 36) {
        run_ask();
        return;
    }
    if (x >= cb_x && x < cb_x + 66 &&
        y >= 20 && y < 20 + 26) {
        clear_chat();
        return;
    }
    if (x >= tl_x && x < tl_x + 104 &&
        y >= 20 && y < 20 + 26) {
        g_tools_on = !g_tools_on;
        snprintf(g_status, sizeof(g_status), "%s",
                 g_tools_on ? "Agent tools enabled" : "Agent tools disabled");
        g_status_err = 0;
        g_need_paint = 1;
        ui_refresh();
        return;
    }
}

int main(void) {
    char shm[24], evname[24];
    snprintf(shm, sizeof(shm), "copilot-%d", proc_getpid());
    snprintf(evname, sizeof(evname), "copilot-ev-%d", proc_getpid());
    if (mui_context_init(&g_ctx, "Copilot", shm, evname,
                         UI_W, UI_H, 640, 440, 0, 0) < 0) {
        const char *msg = "copilot: window init failed\n";
        sys_write(2, msg, strlen(msg));
        return 1;
    }

    mui_widget_init(&g_root, 0, 0, UI_W, UI_H);
    g_root.on_paint = root_paint;
    g_root.on_key = root_key;
    g_root.on_mouse_move = root_mouse_move;
    g_root.on_mouse_down = root_mouse_down;
    g_root.focusable = 1;
    g_ctx.root = &g_root;
    g_ctx.focus = &g_root;
    g_root.focused = 1;

    snprintf(g_status, sizeof(g_status), "Connecting to host model...");
    g_model_loaded = 1;          /* 之后的 status 刷新立即上屏 */
    ui_refresh();

    /* 优先探测宿主机 llama-server（Qwen2.5-Coder-7B / DeepSeek / Gemma）；
     * 可用时无需加载 144MB 本地模型，启动更快。 */
    g_remote_ok = remote_probe();
    if (g_remote_ok) {
        snprintf(g_status, sizeof(g_status),
                 "Ready - Qwen2.5-Coder-7B (llama-server) - autonomous agent");
        g_status_err = 0;
    } else {
        snprintf(g_status, sizeof(g_status), "Loading local fallback model...");
        g_status_err = 0;
        ui_refresh();
        if (model_load(MODEL_PATH) == 0) {
            g_model_ok = 1;
            snprintf(g_status, sizeof(g_status),
                     "Ready - SmolLM2-135M (local fallback) - start host server for Qwen");
            g_status_err = 0;
        } else {
            g_model_ok = 0;
            g_status_err = 1;
            if (!g_status[0])
                snprintf(g_status, sizeof(g_status), "Model load failed");
        }
    }
    ui_refresh();

    for (;;) {
        struct wm_event ev;
        while (pipe_avail(g_ctx.ev_rd) >= (int)sizeof(ev)) {
            int n = pipe_read(g_ctx.ev_rd, &ev, sizeof(ev));
            if (n != sizeof(ev)) break;
            mui_context_dispatch(&g_ctx, &ev);
        }
        if (g_ctx.close_requested) break;
        if (g_need_paint) {
            g_need_paint = 0;
            ui_refresh();
        }
        sys_sleep_ms(8);
    }

    model_free();
    mui_context_destroy(&g_ctx);
    return 0;
}

#endif /* COPILOT_HOST */
