#include <string.h>
#include <stddef.h>
#include <stdint.h>

void *memset(void *s, int c, size_t n) {
    unsigned char *p = (unsigned char*)s;
    unsigned char b = (unsigned char)c;
    /* 内核默认 -O0，逐字节循环在 TCG 下极慢：按 32 位字写入 */
    while (((uintptr_t)p & 3u) && n > 0) { *p++ = b; n--; }
    uint32_t w = (uint32_t)b;
    w |= w << 8;
    w |= w << 16;
    uint32_t *pw = (uint32_t*)p;
    while (n >= 16) {
        pw[0] = w; pw[1] = w; pw[2] = w; pw[3] = w;
        pw += 4; n -= 16;
    }
    while (n >= 4) { *pw++ = w; n -= 4; }
    p = (unsigned char*)pw;
    while (n > 0) { *p++ = b; n--; }
    return s;
}

size_t strlen(const char *s) {
    size_t len = 0;
    while (s[len]) len++;
    return len;
}

int strcmp(const char *s1, const char *s2) {
    while (*s1 && (*s1 == *s2)) {
        s1++;
        s2++;
    }
    return *(unsigned char*)s1 - *(unsigned char*)s2;
}

void *memcpy(void *dest, const void *src, size_t n) {
    unsigned char *d = (unsigned char*)dest;
    const unsigned char *s = (const unsigned char*)src;
    /* 源/目的同余 mod 4 时按 32 位字搬运（内核默认 -O0，字节循环太慢） */
    if ((((uintptr_t)d ^ (uintptr_t)s) & 3u) == 0) {
        while (((uintptr_t)d & 3u) && n > 0) { *d++ = *s++; n--; }
        uint32_t *dw = (uint32_t*)d;
        const uint32_t *sw = (const uint32_t*)s;
        while (n >= 16) {
            dw[0] = sw[0]; dw[1] = sw[1]; dw[2] = sw[2]; dw[3] = sw[3];
            dw += 4; sw += 4; n -= 16;
        }
        while (n >= 4) { *dw++ = *sw++; n -= 4; }
        d = (unsigned char*)dw;
        s = (const unsigned char*)sw;
    }
    while (n > 0) { *d++ = *s++; n--; }
    return dest;
}

void *memmove(void *dest, const void *src, size_t n) {
    unsigned char *d = (unsigned char*)dest;
    const unsigned char *s = (const unsigned char*)src;
    if (d == s || n == 0) return dest;
    if (d < s || (size_t)(d - s) >= n)
        return memcpy(dest, src, n);
    /* 重叠且目标在后：从尾部按字反向复制 */
    d += n;
    s += n;
    if ((((uintptr_t)d ^ (uintptr_t)s) & 3u) == 0) {
        while (((uintptr_t)d & 3u) && n > 0) { *--d = *--s; n--; }
        uint32_t *dw = (uint32_t*)d;
        const uint32_t *sw = (const uint32_t*)s;
        while (n >= 16) {
            dw -= 4; sw -= 4; n -= 16;
            dw[3] = sw[3]; dw[2] = sw[2]; dw[1] = sw[1]; dw[0] = sw[0];
        }
        while (n >= 4) { *--dw = *--sw; n -= 4; }
        d = (unsigned char*)dw;
        s = (const unsigned char*)sw;
    }
    while (n > 0) { *--d = *--s; n--; }
    return dest;
}

int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *x = (const unsigned char*)a;
    const unsigned char *y = (const unsigned char*)b;
    for (size_t i = 0; i < n; i++) {
        if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    }
    return 0;
}

char *strcpy(char *dest, const char *src) {
    char *d = dest;
    while ((*d++ = *src++) != '\0');
    return dest;
}

char *strncpy(char *dest, const char *src, size_t n) {
    size_t i;
    for (i = 0; i < n && src[i]; i++) dest[i] = src[i];
    for (; i < n; i++) dest[i] = '\0';
    return dest;
}

int strncmp(const char *a, const char *b, size_t n) {
    while (n && *a && (*a == *b)) { a++; b++; n--; }
    if (n == 0) return 0;
    return (unsigned char)*a - (unsigned char)*b;
}