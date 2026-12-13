#include "wm_font.h"
#include "unicode_font.h"

static int g_ok;

void wm_font_load(void) {
    g_ok = (ufont_load() == 0);
}

int wm_font_loaded(void) { return g_ok; }

const uint8_t *wm_font_glyph(int cp) {
    return ufont_glyph((uint32_t)cp);
}

const uint8_t *wm_font_glyph_cov(int cp) {
    return ufont_glyph_cov((uint32_t)cp);
}

const uint8_t *wm_font_glyph_cell(int cp, int *stride, int *w, int *h) {
    return ufont_glyph_cell((uint32_t)cp, stride, w, h);
}

int wm_font_width(int cp) {
    return ufont_width((uint32_t)cp);
}
