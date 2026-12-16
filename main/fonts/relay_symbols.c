// Small monochrome fallback for status, rating and weather symbols in messages.
// Each 16-bit row is stored most significant pixel first, independent of host order.
#include "lvgl.h"

LV_FONT_DECLARE(mageai_kana_14);

enum { EMPTY, CELSIUS, FAHRENHEIT, STAR, OUTLINE, SUN, CLOUD, PARTLY, RAIN, SNOW, STORM,
       WIND, FOG, THERMOMETER, CHECK, CROSS, WARNING, DROPLET, MOON, SYMBOL_COUNT };

#define ROW(bits) ((bits) >> 8), ((bits) & 255)
#define FOUR(a,b,c,d) ROW(a), ROW(b), ROW(c), ROW(d)
#define CLOUD_TOP FOUR(0x03c0,0x0420,0x0810,0x381c), FOUR(0x4002,0x4002,0x4002,0x3ffc)
static const uint8_t pixels[SYMBOL_COUNT][24] = {
    [CELSIUS]    = { FOUR(0x3000,0x4800,0x49f8,0x3204), FOUR(0x0400,0x0400,0x0400,0x0400), FOUR(0x0400,0x0400,0x0204,0x01f8) },
    [FAHRENHEIT] = { FOUR(0x3000,0x4800,0x4bfc,0x3200), FOUR(0x0200,0x0200,0x03f8,0x0200), FOUR(0x0200,0x0200,0x0200,0x0200) },
    [STAR]       = { FOUR(0x0180,0x0180,0x03c0,0x03c0), FOUR(0x7ffe,0x3ffc,0x1ff8,0x0ff0), FOUR(0x0ff0,0x1e78,0x1818,0x1008) },
    [OUTLINE]    = { FOUR(0x0180,0x0180,0x0240,0x0240), FOUR(0x7e7e,0x2004,0x1008,0x0810), FOUR(0x0990,0x1668,0x1818,0x1008) },
    [SUN]        = { FOUR(0x0180,0x2184,0x1008,0x03c0), FOUR(0x0420,0x6426,0x6426,0x0420), FOUR(0x03c0,0x1008,0x2184,0x0180) },
    [CLOUD]      = { FOUR(0,0,0,0), CLOUD_TOP },
    [PARTLY]     = { FOUR(0x0800,0x2a00,0x1c00,0x2200), FOUR(0x63c0,0x2420,0x1810,0x381c), FOUR(0x4002,0x4002,0x4002,0x3ffc) },
    [RAIN]       = { CLOUD_TOP, FOUR(0,0x1110,0x2220,0x4440) },
    [SNOW]       = { FOUR(0x0180,0x0990,0x05a0,0x2184), FOUR(0x1188,0x0ff0,0x0ff0,0x1188), FOUR(0x2184,0x05a0,0x0990,0x0180) },
    [STORM]      = { CLOUD_TOP, FOUR(0x0200,0x07c0,0x0080,0x0100) },
    [WIND]       = { FOUR(0,0x0380,0x0440,0x0040), FOUR(0x7f80,0x001c,0x0002,0x1ffc), FOUR(0,0x3fc0,0x0020,0x00c0) },
    [FOG]        = { CLOUD_TOP, FOUR(0,0x1ff8,0,0x3ffc) },
    [THERMOMETER]= { FOUR(0x03c0,0x0240,0x0258,0x0240), FOUR(0x03d8,0x03c0,0x03d8,0x05a0), FOUR(0x07e0,0x07e0,0x07e0,0x03c0) },
    [CHECK]      = { FOUR(0,0,0x0006,0x000c), FOUR(0x0018,0x0030,0x6060,0x30c0), FOUR(0x1980,0x0f00,0x0600,0) },
    [CROSS]      = { FOUR(0,0x300c,0x1818,0x0c30), FOUR(0x0660,0x03c0,0x03c0,0x0660), FOUR(0x0c30,0x1818,0x300c,0) },
    [WARNING]    = { FOUR(0x0180,0x0240,0x0240,0x0420), FOUR(0x0990,0x0990,0x1188,0x1188), FOUR(0x2004,0x2184,0x4002,0x7ffe) },
    [DROPLET]    = { FOUR(0x0180,0x0240,0x0420,0x0420), FOUR(0x0810,0x1008,0x1008,0x1408), FOUR(0x1208,0x0810,0x0420,0x03c0) },
    [MOON]       = { FOUR(0x03c0,0x0480,0x0900,0x1100), FOUR(0x1100,0x1100,0x1080,0x1040), FOUR(0x103c,0x0808,0x0410,0x03e0) },
};

static bool symbol_info(const lv_font_t *font, lv_font_glyph_dsc_t *glyph, uint32_t ch, uint32_t next)
{
    unsigned id;
    switch (ch) {
        case 0xfe0e: case 0xfe0f: id = EMPTY; break; // text/emoji presentation selectors
        case 0x2103: id = CELSIUS; break;
        case 0x2109: id = FAHRENHEIT; break;
        case 0x2605: case 0x2b50: case 0x1f31f: id = STAR; break;
        case 0x2606: id = OUTLINE; break;
        case 0x2600: case 0x1f31e: id = SUN; break;
        case 0x2601: id = CLOUD; break;
        case 0x26c5: case 0x1f324: case 0x1f325: id = PARTLY; break;
        case 0x2602: case 0x2614: case 0x1f326: case 0x1f327: id = RAIN; break;
        case 0x2744: case 0x1f328: id = SNOW; break;
        case 0x26a1: case 0x26c8: case 0x1f329: id = STORM; break;
        case 0x1f32c: case 0x1f4a8: id = WIND; break;
        case 0x1f32b: id = FOG; break;
        case 0x1f321: id = THERMOMETER; break;
        case 0x2705: case 0x2713: case 0x2714: id = CHECK; break;
        case 0x2716: case 0x274c: id = CROSS; break;
        case 0x26a0: id = WARNING; break;
        case 0x1f4a7: id = DROPLET; break;
        case 0x1f319: id = MOON; break;
        default: return false;
    }
    return lv_font_get_glyph_dsc_fmt_txt(font, glyph, 0xe000 + id, next);
}

#define GLYPH(id) [id + 1] = {.bitmap_index = (id) * 24, .adv_w = 16 * 16, .box_w = 16, .box_h = 12}
static const lv_font_fmt_txt_glyph_dsc_t glyphs[SYMBOL_COUNT + 1] = {
    GLYPH(CELSIUS), GLYPH(FAHRENHEIT), GLYPH(STAR), GLYPH(OUTLINE), GLYPH(SUN), GLYPH(CLOUD),
    GLYPH(PARTLY), GLYPH(RAIN), GLYPH(SNOW), GLYPH(STORM), GLYPH(WIND), GLYPH(FOG),
    GLYPH(THERMOMETER), GLYPH(CHECK), GLYPH(CROSS), GLYPH(WARNING), GLYPH(DROPLET), GLYPH(MOON),
};
static const lv_font_fmt_txt_cmap_t map = {
    .range_start = 0xe000, .range_length = SYMBOL_COUNT, .glyph_id_start = 1, .type = LV_FONT_FMT_TXT_CMAP_FORMAT0_TINY,
};
static const lv_font_fmt_txt_dsc_t symbols = {
    .glyph_bitmap = &pixels[0][0], .glyph_dsc = glyphs, .cmaps = &map, .cmap_num = 1, .bpp = 1,
};
const lv_font_t relay_symbols = {
    .get_glyph_dsc = symbol_info, .get_glyph_bitmap = lv_font_get_bitmap_fmt_txt,
    .line_height = 15, .base_line = 2, .dsc = &symbols, .fallback = &mageai_kana_14,
};
