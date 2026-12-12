/* 主机侧 TTF 引擎测试：编译到 PC 上渲染文本为 PGM。
 *   gcc -O2 -DTTF_HOST_TEST -Iuser -o /tmp/ttf_test tools/ttf_render_test.c user/ttf_font.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ttf_font.h"

static unsigned char *read_file(const char *path, unsigned int *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *buf = malloc((size_t)n);
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) {
        fclose(f); free(buf); return NULL;
    }
    fclose(f);
    *size = (unsigned int)n;
    return buf;
}

static int utf8_next(const unsigned char *s, int *pos, unsigned int *cp) {
    unsigned char c = s[*pos];
    if (!c) return 0;
    if (c < 0x80) { *cp = c; *pos += 1; return 1; }
    int n = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : 4;
    unsigned int v = c & (n == 2 ? 0x1F : n == 3 ? 0x0F : 0x07);
    for (int i = 1; i < n; i++) v = (v << 6) | (s[*pos + i] & 0x3F);
    *cp = v;
    *pos += n;
    return 1;
}

int main(int argc, char **argv) {
    if (argc < 2) { printf("usage: %s font.ttf [text]\n", argv[0]); return 1; }
    unsigned int size = 0;
    unsigned char *data = read_file(argv[1], &size);
    if (!data) { printf("read fail\n"); return 2; }
    if (ttf_load_memory(data, size) != 0) { printf("load fail\n"); return 3; }
    printf("loaded %s (%u bytes)\n", argv[1], size);

    const char *text = argc >= 3 ? argv[2] : "HeliumOS 设置 开始 Files 123 你好，世界！";
    int scale = 4;
    int len = (int)strlen(text);
    int width = 0;
    for (int i = 0; i < len; ) {
        unsigned int cp; utf8_next((const unsigned char *)text, &i, &cp);
        int w = ttf_width(cp);
        width += (w ? w : 8) + 1;
    }
    int line_w = width;
    int line_h = 18;
    int img_h = line_h * scale;
    unsigned char *img = malloc((size_t)line_w * scale * img_h);
    memset(img, 32, (size_t)line_w * scale * img_h);

    int x = 0;
    for (int i = 0; i < len; ) {
        unsigned int cp; utf8_next((const unsigned char *)text, &i, &cp);
        int w = ttf_width(cp);
        if (!w) w = 8;
        const unsigned char *g = ttf_glyph_cov(cp);
        if (!g) printf("missing U+%04X\n", cp);
        for (int y = 0; y < 16; y++)
            for (int xx = 0; xx < w; xx++) {
                int a = g ? g[y * 16 + xx] : 0;
                if (!a) continue;
                for (int sy = 0; sy < scale; sy++)
                    for (int sx = 0; sx < scale; sx++) {
                        int dstx = (x + xx) * scale + sx;
                        int dsty = (2 + y) * scale + sy;
                        img[dsty * line_w * scale + dstx] =
                            (unsigned char)(32 + (255 - 32) * a / 255);
                    }
            }
        x += w + 1;
    }

    FILE *out = fopen("/tmp/ttf_test.pgm", "wb");
    if (!out) { printf("write fail\n"); return 4; }
    fprintf(out, "P5\n%d %d\n255\n", line_w * scale, img_h);
    fwrite(img, 1, (size_t)line_w * scale * img_h, out);
    fclose(out);
    printf("wrote /tmp/ttf_test.pgm %dx%d\n", line_w * scale, img_h);
    return 0;
}
