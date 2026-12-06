/*
 * Released into the public domain by Tré Dudman - 2026
 * For licensing and more info see https://github.com/Tremus/xhl
 *
 * All code in this file is released into the public domain. However, the rasteriser is based on font-rs by Raph
 * Levien (https://github.com/raphlinus/font-rs, src/raster.rs Copyright 2015 Google Inc., src/accumulate.rs
 * Copyright 2018 Google Inc.; see "Inside the fastest font renderer in the world", 2016), which is licensed under
 * the Apache License 2.0 (https://github.com/raphlinus/font-rs/blob/master/LICENSE). Its terms likely also apply to the
 * rasteriser, so keep this notice and include the Apache 2.0 licence when redistributing. The same technique is
 * used by stb_truetype v2's rasteriser.
 *
 * TrueType font loading & rasterising
 * All strings are assumed to be UTF8. Nothing here allocates or touches global state
 *
 * FEATURES:
 * - TrueType outlines ('glyf', including composites)
 * - cmap formats 4 & 12
 * - Variable fonts (fvar, avar v1, HVAR, gvar)
 * - Greyscale & LCD subpixel rasterising
 * - Vertical only hinting of Latin blue zones
 *
 * NOT PLANNED:
 * - Kerning
 * - Horizontal hinting
 * - CFF ('OTTO'), WOFF, and font collections ('ttcf')
 *
 * DESIGN:
 * - XFont is a plain struct you own. xfont_init fills it from font data in memory and nothing touches it after that,
 *   so you can share it between threads and plugin instances
 * - XFontInstance holds everything derived from one set of axis values (eg. one weight, 100-900). Keep one per weight
 * - Batch calls take N in, write N out into your buffers, and return an XFontResult
 * - A codepoint the font has no glyph for maps to glyph 0. That's data, not an error
 * - Everything is in unscaled font units. Multiply by size / units_per_em yourself
 * - Variation maths follows the OpenType spec, in float. The only fixed point is where the spec demands it:
 *   normalised axis coords end up as exact 2.14 values. Deltas & advances aren't rounded
 *
 * BUILDING:
 * Simply #define XHL_FONT_IMPL in one of your build targets before including this header
 * Link with -lm on Linux
 *
 * PERFORMANCE:
 * InterVariable.ttf at 13px, weight 500, Windows, Release, one pinned core. Median of 15 batches with hot caches, with
 * one benchmark running all three libraries on the same glyphs. Unhinted, light LCD filter, same as XVG draws.
 * "Layout" is decoding, cmap, advances & wrapping a 625 glyph paragraph. "Raster" is per glyph, over that paragraph's
 * 44 distinct glyphs. "4x4" is the default oversampling (XFONT__OVERSAMPLE), "1x1" turns it off.
 * stb_truetype has no variable fonts (default instance only), no LCD, no hinting, and mallocs inside every raster call
 *
 *                         FreeType 2.14   stb_truetype   xfont 4x4      xfont 1x1
 *   Init                  9.3 us          0.05 us        5.6 us         5.6 us
 *   Layout, paragraph     27 us           7.1 us         7.4 us         7.3 us
 *   Raster, grey          1.5 us          1.2 us         2.0 us         1.3 us
 *   Raster, LCD           3.4 us          -              3.1 us         1.7 us
 *   Lines of code         225k cmake      5.0k           2.5k
 *                         114k custom SCU
 */

// Example program: Print "Hello" as ASCII art
#if 0
#define XHL_FONT_IMPL

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <xhl/font.h>

int main()
{
    // xfont reads the file in place, so it must stay alive as long as the XFont does
    FILE* fp = fopen("/path/to/InterVariable.ttf", "rb");
    if (!fp)
        return 1;
    fseek(fp, 0, SEEK_END);
    long len = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    void* data = malloc(len);
    fread(data, 1, len, fp);
    fclose(fp);

    static XFont font; // ~9kb. Too big for some stacks
    XFontStatus  status = xfont_init(&font, data, len, XFONT_SCRIPT_LATIN);
    if (status < 0)
    {
        fprintf(stderr, "Failed to load font: %s\n", xfont_status_string(status));
        return 1;
    }

    // Static fonts warn that they have no 'wght' axis. Harmless
    XFontAxisValue weight = {XFONT_TAG('w', 'g', 'h', 't'), 600};
    XFontInstance  inst;
    xfont_instance_init(&font, &inst, &weight, 1);

    const char* text = "Hello";
    uint32_t    codepoints[16];
    uint16_t    glyphs[16];
    float       advances[16];
    int         n = 0;
    for (; text[n]; n++)
        codepoints[n] = (uint8_t)text[n];
    xfont_codepoints_to_glyphs(&font, codepoints, n, glyphs, 16);
    xfont_advances(&font, &inst, glyphs, n, advances, 16);

    // Allocate once, then reuse for every glyph
    size_t outline_mem_len = xfont_outline_mem_size(&font);
    void*  outline_mem     = malloc(outline_mem_len);

    // Only uses 'outline_mem' during the call
    XFontHints hints;
    xfont_hints_init(&font, &inst, outline_mem, outline_mem_len, &hints);

    const float    scale = 24.0f / font.units_per_em; // 24px
    float          pen_x = 0;
    static uint8_t pixels[64 * 64];
    static uint8_t raster_working_memory[1 << 20];
    for (int i = 0; i < n; i++)
    {
        XFontGlyphOutline outline;
        status = xfont_outline(&font, &inst, glyphs[i], outline_mem, outline_mem_len, &outline);
        if (status == XFONT_OK)
        {
            xfont_hint(&hints, scale, &outline, (XFontPoint*)outline.points, &outline); // Hint in place

            // Subpixel positioning. The fraction goes to the rasteriser, the whole part is where you'd draw the bitmap
            float          x_offset = pen_x - floorf(pen_x);
            XFontBitmapBox box      = xfont_raster_box(&outline, scale, x_offset, XFONT_RASTER_GREY);
            if (box.width <= 64 && box.height <= 64)
                status = xfont_raster(
                    &outline,
                    scale,
                    x_offset,
                    XFONT_RASTER_GREY,
                    box,
                    pixels,
                    64,
                    raster_working_memory,
                    sizeof(raster_working_memory));
            for (int y = 0; status == XFONT_OK && y < box.height; y++)
            {
                for (int x = 0; x < box.width; x++)
                    fputc(" .:-=+*#%@"[pixels[y * 64 + x] * 10 / 256], stderr);
                fputc('\n', stderr);
            }
        }
        pen_x += advances[i] * scale;
    }

    free(outline_mem);
    free(data);
    return 0;
}
#endif // Example program: Print "Hello" as ASCII art

#ifndef XHL_FONT_H
#define XHL_FONT_H

#include <stddef.h>
#include <stdint.h>

#define XFONT_TAG(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

enum
{
    XFONT_MAX_AXES    = 16,
    XFONT_MAX_REGIONS = 256, // HVAR variation regions. xfont_init fails fonts with more
    XFONT_MAX_PAGES   = 16,  // cmap pages (256 glyph ids each) built by xfont_init

    XFONT_MAX_COMPONENT_DEPTH = 8,       // Composite glyph nesting. xfont_outline fails anything deeper
    XFONT_MAX_OUTLINE_MEM     = 1 << 20, // xfont_init fails fonts whose maxp says outlines need more memory than this

    XFONT_MAX_RASTER_SIZE = 4096, // Bitmap width and height limit, in pixels
};

typedef enum XFontStatus
{
    XFONT_OK = 0,

    // Warnings (> 0). The call still did its job
    XFONT_WARN_PAGES_FULL = 1, // xfont_init: some requested cmap pages didn't fit. Their lookups are slower, not wrong
    XFONT_WARN_UNKNOWN_AXIS,   // xfont_instance_init: a value was for an axis the font doesn't have. It's ignored
    XFONT_WARN_AVAR2_IGNORED,  // xfont_init: avar version 2. Only its version 1 segment maps are applied

    // Errors (< 0)
    XFONT_ERR_OUT_FULL              = -1, // Batch calls: the output buffer is smaller than the input. See XFontResult
    XFONT_ERR_TRUNCATED             = -2, // The file, or a table, is shorter than its contents say
    XFONT_ERR_NOT_SFNT              = -3, // Not a font file
    XFONT_ERR_CFF                   = -4, // OpenType with CFF outlines ('OTTO')
    XFONT_ERR_COLLECTION            = -5, // Font collection ('ttcf', .ttc)
    XFONT_ERR_WOFF                  = -6, // Compressed web font
    XFONT_ERR_MISSING_TABLE         = -7,
    XFONT_ERR_BAD_TABLE             = -8, // A table's values are invalid
    XFONT_ERR_NO_UNICODE_CMAP       = -9,
    XFONT_ERR_VARIABLE_NO_HVAR      = -10, // Variable font without HVAR. We'd need gvar phantom points for advances
    XFONT_ERR_TOO_MANY_AXES         = -11,
    XFONT_ERR_TOO_MANY_REGIONS      = -12,
    XFONT_ERR_VARIABLE_NO_GVAR      = -13,
    XFONT_ERR_OUTLINE_MEM           = -14, // xfont_init: maxp says outlines need more than XFONT_MAX_OUTLINE_MEM
    XFONT_ERR_OUTLINE_TOO_BIG       = -15, // xfont_outline: the glyph doesn't fit the memory given (or breaks maxp)
    XFONT_ERR_BAD_GLYPH             = -16, // Invalid glyph data. For xfont_raster, invalid contour ends
    XFONT_ERR_RASTER_WORKING_MEMORY = -17, // xfont_raster: less memory than xfont_raster_working_memory_size
    XFONT_ERR_RASTER_BOX = -18, // xfont_raster: the box is negative, over XFONT_MAX_RASTER_SIZE, or wider than
                                // the stride
} XFontStatus;

// How far a batch call got. There's no shaping, so it's always one output per input, 'in_consumed' always equals
// 'out_written', and the only possible error is XFONT_ERR_OUT_FULL (output capacity < input count).
// To continue, call again starting from input 'in_consumed' with a fresh output buffer
typedef struct XFontResult
{
    XFontStatus status;
    int         in_consumed;
    int         out_written;
} XFontResult;

// Extra cmap pages for xfont_init to build. 0x00 (ASCII, Latin-1) & 0x20 (punctuation, currency) are always built
typedef enum XFontScript
{
    XFONT_SCRIPT_LATIN    = 1 << 0, // 0x01, 0x02: Latin Extended A/B (Central European, Turkish, Romanian)
    XFONT_SCRIPT_GREEK    = 1 << 1, // 0x03
    XFONT_SCRIPT_CYRILLIC = 1 << 2, // 0x04
    XFONT_SCRIPT_SYMBOLS  = 1 << 3, // 0x21 (arrows, ™), 0x22 (maths: − ≤ ≥ ∞)
} XFontScript;

typedef struct XFontAxis
{
    uint32_t tag;           // eg. XFONT_TAG('w', 'g', 'h', 't')
    float    min, def, max; // Design coordinates
} XFontAxis;

typedef struct XFont
{
    const uint8_t* data;
    uint32_t       len;

    // Absolute offsets into 'data', 0 when absent. Bounds checked by xfont_init
    uint32_t hhea, os2, hmtx, avar, maxp, loca, glyf, gvar;
    uint32_t hmtx_len, glyf_len;
    uint32_t cmap;       // The Unicode subtable in use
    uint32_t hvar_store; // HVAR's item variation store
    uint32_t hvar_map;   // HVAR's advance width mapping, 0 when glyph ids are used directly

    uint16_t loca_long;   // head.indexToLocFormat: 1 = 32-bit offsets
    uint16_t cmap_format; // 4 or 12
    uint16_t units_per_em;
    uint16_t num_glyphs;
    uint16_t num_hmetrics;

    int       num_axes;
    XFontAxis axes[XFONT_MAX_AXES];

    // Fast cmap lookups. page_of_block[cp >> 8] is either an index into 'pages', XFONT_PAGE_NONE (binary search the
    // cmap), or XFONT_PAGE_EMPTY (the font has no glyphs in that block)
    uint8_t  page_of_block[256];
    int      num_pages;
    uint16_t pages[XFONT_MAX_PAGES][256];
} XFont;

enum
{
    XFONT_PAGE_EMPTY = 0xfe,
    XFONT_PAGE_NONE  = 0xff,
};

typedef struct XFontAxisValue
{
    uint32_t tag;
    float    value; // Design coordinate, eg. 600 for wght
} XFontAxisValue;

typedef struct XFontInstance
{
    float coords[XFONT_MAX_AXES]; // Normalised -1..1 after avar, exact 2.14 values. All 0 = the font's defaults
    float region_scalars[XFONT_MAX_REGIONS]; // HVAR region scalars at 'coords'
} XFontInstance;

typedef struct XFontPoint
{
    float x, y; // Font units, y up, relative to the glyph origin
} XFontPoint;

// A glyph outline made of quadratic segments. Each contour is a closed run of points: on, control, on, ..., on
// The last point repeats the first, so segment k of a contour starting at point s is points s+2k, s+2k+1, s+2k+2.
// Straight lines are segments with their control point halfway between the ends
typedef struct XFontGlyphOutline
{
    int               num_points, num_contours;
    const XFontPoint* points;      // Lives in the memory you gave xfont_outline
    const uint16_t*   contour_end; // Index of each contour's last point (the repeat of its first)
} XFontGlyphOutline;

typedef enum XFontRasterMode
{
    XFONT_RASTER_GREY = 0, // 1 byte per pixel
    // Meant for horizontal RGB striped displays
    // 4 bytes per pixel: R, G, B, 0. Ready to copy into an RGBA8 texture (OpenGL or similar)
    // Uses a 3 tap version of FreeType's light filter (FT_LCD_FILTER_LIGHT).
    // Meant for gamma correct blending
    XFONT_RASTER_LCD = 1,
    // Same as above but with BGR0 layout. BGR displays are less common, but they're out there
    XFONT_RASTER_LCD_BGR = 2,
} XFontRasterMode;

// Where a glyph's bitmap sits, in whole pixels
typedef struct XFontBitmapBox
{
    int left;          // Pixels right of the glyph origin
    int top;           // Pixels above the baseline
    int width, height; // Pixels. Rows are top to bottom
} XFontBitmapBox;

// 'data' must outlive 'font'. 'scripts' is a mask of XFontScript. Returns an error (< 0), a warning (> 0) or XFONT_OK
XFontStatus xfont_init(XFont* font, const void* data, size_t len, unsigned scripts);

// Axes not in 'values' get their default. Fonts without variations get an all-default instance
XFontStatus xfont_instance_init(const XFont* font, XFontInstance* inst, const XFontAxisValue* values, int num_values);

XFontResult xfont_codepoints_to_glyphs(
    const XFont*    font,
    const uint32_t* in_codepoints,
    int             num_in,
    uint16_t*       out_glyphs,
    int             num_out);

// Horizontal advances in font units (multiply by size / units_per_em) with HVAR applied for 'inst'. Not rounded.
// 'inst' may be NULL for the font's defaults. Glyph ids past the font's glyph count get 0
XFontResult
xfont_advances(const XFont* font, const XFontInstance* inst, const uint16_t* glyphs, int n, float* advances, int cap);

// Bytes xfont_outline needs for any glyph in this font, read from maxp. Never more than XFONT_MAX_OUTLINE_MEM
size_t xfont_outline_mem_size(const XFont* font);

// Writes the outline of 'glyph' at 'inst' (NULL for the defaults) into 'mem'. Valid until you reuse 'mem'.
// 'mem_len' can be less than xfont_outline_mem_size, in which case only glyphs that don't fit fail
// (XFONT_ERR_OUTLINE_TOO_BIG). Empty glyphs and glyph ids past the font's glyph count give 0 points
XFontStatus xfont_outline(
    const XFont*         font,
    const XFontInstance* inst,
    uint16_t             glyph,
    void*                mem,
    size_t               mem_len,
    XFontGlyphOutline*   out);

// Rasterising. 'scale' is pixels per font unit (size_px / units_per_em). 'x_offset' shifts the glyph right by a
// fraction of a pixel for subpixel positioning. Use 0 for whole pixels

// Returns a box holding every pixel the outline touches, with edges rounded to 1/64 px. LCD boxes reach 1 subpixel
// further each side for the filter. Empty outlines give an empty box
XFontBitmapBox xfont_raster_box(const XFontGlyphOutline* outline, float scale, float x_offset, XFontRasterMode mode);

// Bytes of working memory xfont_raster needs for 'box'. 0 if the box is invalid (see XFONT_ERR_RASTER_BOX)
size_t xfont_raster_working_memory_size(XFontBitmapBox box, XFontRasterMode mode);

// Writes linear coverage (0-255, the fraction of each pixel inside the outline, non-zero winding) into 'pixels'.
// That's box.height rows, 'stride' bytes apart, each box.width pixels of 1 byte (grey) or 4 bytes (LCD, LCD_BGR).
// 'box' normally comes from xfont_raster_box. Anything outside it is clipped.
// 'working_memory' must be xfont_raster_working_memory_size(box, mode) bytes
XFontStatus xfont_raster(
    const XFontGlyphOutline* outline,
    float                    scale,
    float                    x_offset,
    XFontRasterMode          mode,
    XFontBitmapBox           box,
    uint8_t*                 pixels,
    int                      stride,
    void*                    working_memory,
    size_t                   working_memory_len);

// In font units. Uses hhea, unless the font asks for OS/2 typo metrics (USE_TYPO_METRICS) or hhea's are all 0 (old
// fonts that only filled in OS/2). 'descender' is negative
void xfont_get_vmetrics(const XFont* font, int* ascender, int* descender, int* line_gap);

const char* xfont_status_string(XFontStatus status);

// ---- Vertical only hinting ----
// Works like FreeType's light auto-hinter (autofit). Points only move in y, so advances & horizontal positions stay as
// designed.
// Blue zones are heights lots of glyphs share. Each zone is measured per instance from reference glyphs. 'ref' is where
// flat glyphs end (top of x), 'shoot' is where round ones end (top of o, which overshoots so it looks as tall).
// xfont_hint then copies what autofit does:
// - Scales y by up to 2px over the em so the x-height's overshoot lands on a whole pixel. Rounds up from 3/8 px
// - Snaps each zone's ref to the nearest pixel. Zones under 3/4 px tall put their shoot 0, 1/2 or 1 px beyond that
//   (overshoots under 1/2 px vanish). Taller zones snap their shoot to its own nearest pixel
// - Snaps the glyph's top & bottom to the nearest zone edge on that side within em / 40 (at most 1/2 px)
// - Maps every point's y piecewise linearly between those snapped heights. Points beyond the outermost ones move with
//   them
// Horizontal stems between zones (eg. the bar of e) aren't snapped
enum
{
    XFONT_ZONE_DESCENDER = 0, // Bottom of p
    XFONT_ZONE_BASELINE,
    XFONT_ZONE_X_HEIGHT,
    XFONT_ZONE_CAP_HEIGHT,
    XFONT_ZONE_ASCENDER, // Top of h
    XFONT_NUM_ZONES,
};

typedef struct XFontZone
{
    float ref, shoot; // Font units. 'shoot' is beyond 'ref' (above it in top zones, below in bottom ones) or equal
    int   found;      // 0 when the font has none of the zone's reference glyphs. The zone is then not used
} XFontZone;

typedef struct XFontHints
{
    XFontZone zones[XFONT_NUM_ZONES];
    float     max_height; // Font units. The em, or the furthest zone if it's beyond that. Limits the x-height fit
    float     snap_dist;  // Font units. Glyph tops/bottoms this close to a zone edge snap to it (em / 40)
} XFontHints;

// Measures the zones of 'inst' (NULL for the defaults). 'mem' is only scratch during the call, and
// xfont_outline_mem_size bytes is always enough. Reference glyphs that fail to load are skipped, and the first error
// is returned after measuring the rest
XFontStatus
xfont_hints_init(const XFont* font, const XFontInstance* inst, void* mem, size_t mem_len, XFontHints* hints);

// Hints 'outline' for 'scale' (pixels per font unit). Writes outline->num_points to 'points' and sets 'out' to the
// hinted outline. To hint in place, 'points' may be the outline's own points and 'out' may be 'outline'.
// It's still in font units, so rasterise with the same scale. Shares contour ends with 'outline'
void xfont_hint(
    const XFontHints*        hints,
    float                    scale,
    const XFontGlyphOutline* outline,
    XFontPoint*              points,
    XFontGlyphOutline*       out);

#endif // XHL_FONT_H

#ifdef XHL_FONT_IMPL
#undef XHL_FONT_IMPL

#include <math.h>
#include <string.h>
#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <xmmintrin.h>
#define XFONT__SSE 1
#endif

static inline uint16_t xfont__u16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
static inline int16_t  xfont__s16(const uint8_t* p) { return (int16_t)xfont__u16(p); }
static inline uint32_t xfont__u32(const uint8_t* p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static inline int32_t xfont__s32(const uint8_t* p) { return (int32_t)xfont__u32(p); }

// Binary search of the Unicode subtable. The slow path behind xfont_codepoints_to_glyphs's pages
static uint16_t xfont__cmap_search(const XFont* f, uint32_t cp)
{
    const uint8_t* d   = f->data;
    const uint32_t sub = f->cmap;
    uint32_t       g   = 0;
    if (f->cmap_format == 4)
    {
        if (cp > 0xffff)
            return 0;
        const uint32_t seg_count = xfont__u16(d + sub + 6) / 2;
        const uint32_t ends      = sub + 14;
        const uint32_t starts    = ends + 2 * seg_count + 2;
        const uint32_t deltas    = starts + 2 * seg_count;
        const uint32_t ranges    = deltas + 2 * seg_count;

        uint32_t lo = 0, hi = seg_count; // First segment whose end >= cp
        while (lo < hi)
        {
            uint32_t mid = (lo + hi) / 2;
            uint32_t end = xfont__u16(d + ends + 2 * mid);
            if (end < cp)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (lo == seg_count)
            return 0;
        const uint32_t start = xfont__u16(d + starts + 2 * lo);
        if (cp < start)
            return 0;
        const uint16_t delta        = xfont__u16(d + deltas + 2 * lo);
        const uint32_t range_offset = xfont__u16(d + ranges + 2 * lo);
        if (range_offset == 0)
            g = (cp + delta) & 0xffff;
        else if (range_offset != 0xffff) // 0xffff: some fonts use it for "no glyph". It can't be a real offset
        {
            // idRangeOffset is relative to its own position in the array
            uint32_t at = ranges + 2 * lo + range_offset + 2 * (cp - start);
            if ((uint64_t)at + 2 > f->len)
                return 0;
            g = xfont__u16(d + at);
            if (g)
                g = (g + delta) & 0xffff;
        }
    }
    else // 12
    {
        const uint32_t num_groups = xfont__u32(d + sub + 12);
        const uint32_t groups     = sub + 16;

        uint32_t lo = 0, hi = num_groups; // First group whose end >= cp
        while (lo < hi)
        {
            uint32_t mid = (lo + hi) / 2;
            uint32_t end = xfont__u32(d + groups + 12 * mid + 4);
            if (end < cp)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (lo == num_groups)
            return 0;
        const uint32_t start = xfont__u32(d + groups + 12 * lo);
        if (cp < start)
            return 0;
        g = xfont__u32(d + groups + 12 * lo + 8) + (cp - start);
    }
    return g < f->num_glyphs ? (uint16_t)g : 0;
}

// Outline memory. xfont_outline_mem_size (from maxp) and xfont_outline (from the glyph) use the same sums, so a size
// from one always fits the other
static inline size_t xfont__al(size_t n) { return (n + 7) & ~(size_t)7; }
// Held while a composite's components load. Its k component offsets plus 4 phantom points
static inline size_t xfont__comp_bytes(uint32_t k) { return 2 * xfont__al(4 * ((size_t)k + 4)); }
// gvar working memory for m points, plus 4 phantom points
static inline size_t xfont__gvar_bytes(uint32_t m)
{
    return 4 * xfont__al(4 * ((size_t)m + 4)) + xfont__al((size_t)m + 4) + 2 * xfont__al(2 * ((size_t)m + 4));
}
// All the memory for a glyph with this many points and contours (TrueType form), and 'stack' bytes of working memory
static inline size_t xfont__outline_bytes(uint32_t points, uint32_t contours, size_t stack)
{
    return 8 // Aligning the caller's pointer
           + 2 * xfont__al(4 * ((size_t)points + 4)) + xfont__al((size_t)points + 4) + xfont__al(2 * (size_t)contours) +
           xfont__al(sizeof(XFontPoint) * (2 * (size_t)points + contours)) + xfont__al(2 * (size_t)contours) + stack;
}

static inline uint32_t xfont__component_size(uint32_t flags)
{
    uint32_t size = 4 + ((flags & 0x0001) ? 4 : 2); // ARG_1_AND_2_ARE_WORDS
    if (flags & 0x0008)                             // WE_HAVE_A_SCALE
        size += 2;
    else if (flags & 0x0040) // WE_HAVE_AN_X_AND_Y_SCALE
        size += 4;
    else if (flags & 0x0080) // WE_HAVE_A_TWO_BY_TWO
        size += 8;
    return size;
}

// Per-axis scalar of a variation region at normalised coordinate v, as the spec's pseudo-code (OpenType font
// variations overview, "Algorithm for interpolation of instance values")
static inline float xfont__axis_scalar(float start, float peak, float end, float v)
{
    if (start > peak || peak > end)
        return 1;
    if (start < 0 && end > 0 && peak != 0)
        return 1;
    if (peak == 0 || v == peak)
        return 1;
    if (v < start || v > end)
        return 0;
    return v < peak ? (v - start) / (peak - start) : (end - v) / (end - peak);
}

XFontStatus xfont_init(XFont* f, const void* data, size_t len, unsigned scripts)
{
    memset(f, 0, sizeof(*f));
    memset(f->page_of_block, XFONT_PAGE_NONE, sizeof(f->page_of_block));
    const uint8_t* d = (const uint8_t*)data;
    if (len < 12 || len > 0x7fffffff)
        return XFONT_ERR_TRUNCATED;
    f->data = d;
    f->len  = (uint32_t)len;

    XFontStatus warning = XFONT_OK;

    // Table directory. Only the tables we use are bounds checked, so a broken table we ignore can't fail the font
    uint32_t head = 0, head_len = 0, maxp_len = 0, hhea_len = 0, os2_len = 0, loca_len = 0, gvar_len = 0;
    uint32_t cmap = 0, cmap_len = 0, fvar = 0, fvar_len = 0, avar_len = 0, hvar = 0, hvar_len = 0;
    {
        const uint32_t version = xfont__u32(d);
        if (version == XFONT_TAG('O', 'T', 'T', 'O'))
            return XFONT_ERR_CFF;
        if (version == XFONT_TAG('t', 't', 'c', 'f'))
            return XFONT_ERR_COLLECTION;
        if (version == XFONT_TAG('w', 'O', 'F', 'F') || version == XFONT_TAG('w', 'O', 'F', '2'))
            return XFONT_ERR_WOFF;
        if (version != 0x00010000 && version != XFONT_TAG('t', 'r', 'u', 'e'))
            return XFONT_ERR_NOT_SFNT;

        const uint32_t num_tables = xfont__u16(d + 4);
        if (12 + 16 * num_tables > len)
            return XFONT_ERR_TRUNCATED;
        for (uint32_t i = 0; i < num_tables; i++)
        {
            const uint8_t* rec    = d + 12 + 16 * i;
            const uint32_t tag    = xfont__u32(rec);
            const uint32_t offset = xfont__u32(rec + 8);
            const uint32_t length = xfont__u32(rec + 12);

            uint32_t* off_out = NULL;
            uint32_t* len_out = NULL;
            switch (tag)
            {
            case XFONT_TAG('h', 'e', 'a', 'd'):
                off_out = &head, len_out = &head_len;
                break;
            case XFONT_TAG('m', 'a', 'x', 'p'):
                off_out = &f->maxp, len_out = &maxp_len;
                break;
            case XFONT_TAG('h', 'h', 'e', 'a'):
                off_out = &f->hhea, len_out = &hhea_len;
                break;
            case XFONT_TAG('h', 'm', 't', 'x'):
                off_out = &f->hmtx, len_out = &f->hmtx_len;
                break;
            case XFONT_TAG('O', 'S', '/', '2'):
                off_out = &f->os2, len_out = &os2_len;
                break;
            case XFONT_TAG('c', 'm', 'a', 'p'):
                off_out = &cmap, len_out = &cmap_len;
                break;
            case XFONT_TAG('l', 'o', 'c', 'a'):
                off_out = &f->loca, len_out = &loca_len;
                break;
            case XFONT_TAG('g', 'l', 'y', 'f'):
                off_out = &f->glyf, len_out = &f->glyf_len;
                break;
            case XFONT_TAG('g', 'v', 'a', 'r'):
                off_out = &f->gvar, len_out = &gvar_len;
                break;
            case XFONT_TAG('f', 'v', 'a', 'r'):
                off_out = &fvar, len_out = &fvar_len;
                break;
            case XFONT_TAG('a', 'v', 'a', 'r'):
                off_out = &f->avar, len_out = &avar_len;
                break;
            case XFONT_TAG('H', 'V', 'A', 'R'):
                off_out = &hvar, len_out = &hvar_len;
                break;
            default:
                break;
            }
            if (!off_out)
                continue;
            if (offset == 0 || offset > len || length > len - offset)
                return XFONT_ERR_TRUNCATED;
            *off_out = offset;
            *len_out = length;
        }
        if (!head || !f->maxp || !f->hhea || !f->hmtx || !cmap || !f->loca || !f->glyf)
            return XFONT_ERR_MISSING_TABLE;
    }

    // head, maxp, hhea, hmtx, OS/2, loca
    {
        if (head_len < 54 || maxp_len < 32 || hhea_len < 36)
            return XFONT_ERR_TRUNCATED;
        // Must be maxp 1.0 (TrueType). xfont_outline_mem_size reads its limits
        if (xfont__u32(d + f->maxp) != 0x00010000)
            return XFONT_ERR_BAD_TABLE;
        f->units_per_em = xfont__u16(d + head + 18);
        f->num_glyphs   = xfont__u16(d + f->maxp + 4);
        f->num_hmetrics = xfont__u16(d + f->hhea + 34);
        if (f->units_per_em < 16 || f->units_per_em > 16384 || f->num_glyphs == 0 || f->num_hmetrics == 0)
            return XFONT_ERR_BAD_TABLE;
        if ((uint64_t)f->num_hmetrics * 4 > f->hmtx_len)
            return XFONT_ERR_TRUNCATED;
        if (os2_len < 78) // Too old for typo metrics. Ignore it
            f->os2 = 0;

        const int16_t loc_format = xfont__s16(d + head + 50);
        if (loc_format != 0 && loc_format != 1)
            return XFONT_ERR_BAD_TABLE;
        f->loca_long = (uint16_t)loc_format;
        if (((uint64_t)f->num_glyphs + 1) * (f->loca_long ? 4 : 2) > loca_len)
            return XFONT_ERR_TRUNCATED;
    }

    // cmap. Pick the best Unicode subtable we can read. Prefer format 12 (full repertoire), then Windows BMP (3, 1),
    // then the Unicode platform's BMP subtables
    {
        if (cmap_len < 4)
            return XFONT_ERR_TRUNCATED;
        const uint32_t num_subtables = xfont__u16(d + cmap + 2);
        if (4 + 8 * num_subtables > cmap_len)
            return XFONT_ERR_TRUNCATED;
        int best_score = 0;
        for (uint32_t i = 0; i < num_subtables; i++)
        {
            const uint8_t* rec      = d + cmap + 4 + 8 * i;
            const uint16_t platform = xfont__u16(rec);
            const uint16_t encoding = xfont__u16(rec + 2);
            const uint32_t offset   = xfont__u32(rec + 4);
            if (offset > cmap_len - 2)
                continue;
            const uint16_t format = xfont__u16(d + cmap + offset);

            int score = 0;
            if (format == 12 &&
                ((platform == 3 && encoding == 10) || (platform == 0 && (encoding == 4 || encoding == 6))))
                score = 3;
            else if (format == 4 && platform == 3 && encoding == 1)
                score = 2;
            else if (format == 4 && platform == 0 && encoding <= 3)
                score = 1;
            if (score > best_score)
            {
                best_score     = score;
                f->cmap        = cmap + offset;
                f->cmap_format = format;
            }
        }
        if (best_score == 0)
            return XFONT_ERR_NO_UNICODE_CMAP;

        // Validate the arrays the search reads against the end of the file, not the subtable. Old fonts get format 4's
        // length field wrong
        const uint64_t avail = len - f->cmap;
        if (f->cmap_format == 4)
        {
            if (avail < 14)
                return XFONT_ERR_TRUNCATED;
            const uint32_t seg_x2 = xfont__u16(d + f->cmap + 6);
            if (seg_x2 == 0 || (seg_x2 & 1))
                return XFONT_ERR_BAD_TABLE;
            if (16 + 4 * (uint64_t)seg_x2 > avail)
                return XFONT_ERR_TRUNCATED;
        }
        else
        {
            if (avail < 16)
                return XFONT_ERR_TRUNCATED;
            const uint32_t num_groups = xfont__u32(d + f->cmap + 12);
            if (16 + 12 * (uint64_t)num_groups > avail)
                return XFONT_ERR_TRUNCATED;
        }
    }

    // fvar
    if (fvar)
    {
        if (fvar_len < 16)
            return XFONT_ERR_TRUNCATED;
        const uint32_t axes_offset = xfont__u16(d + fvar + 4);
        const uint32_t axis_count  = xfont__u16(d + fvar + 8);
        const uint32_t axis_size   = xfont__u16(d + fvar + 10);
        if (axis_count > XFONT_MAX_AXES)
            return XFONT_ERR_TOO_MANY_AXES;
        if (axis_size < 20)
            return XFONT_ERR_BAD_TABLE;
        if (axes_offset + (uint64_t)axis_count * axis_size > fvar_len)
            return XFONT_ERR_TRUNCATED;
        f->num_axes = (int)axis_count;
        for (uint32_t i = 0; i < axis_count; i++)
        {
            const uint8_t* rec = d + fvar + axes_offset + axis_size * i;
            XFontAxis*     a   = &f->axes[i];
            a->tag             = xfont__u32(rec);
            a->min             = xfont__s32(rec + 4) / 65536.0f; // 16.16 in the file
            a->def             = xfont__s32(rec + 8) / 65536.0f;
            a->max             = xfont__s32(rec + 12) / 65536.0f;
            // The spec requires min <= def <= max. Clamp anyway so normalisation never divides by a negative range
            if (a->min > a->def)
                a->min = a->def;
            if (a->max < a->def)
                a->max = a->def;
        }
    }

    // avar. Ignored if its axis count doesn't match fvar's, since we can't tell which axes it's for
    if (f->avar)
    {
        uint32_t       p          = 8;
        const uint32_t major      = avar_len >= 8 ? xfont__u16(d + f->avar) : 0;
        const uint32_t axis_count = avar_len >= 8 ? xfont__u16(d + f->avar + 6) : 0;
        if ((major != 1 && major != 2) || axis_count != (uint32_t)f->num_axes)
            p = 0;
        for (int i = 0; p && i < f->num_axes; i++)
        {
            if (p + 2 > avar_len)
                return XFONT_ERR_TRUNCATED;
            p += 2 + 4 * xfont__u16(d + f->avar + p);
            if (p > avar_len)
                return XFONT_ERR_TRUNCATED;
        }
        if (!p)
            f->avar = 0;
        else if (major == 2)
            warning = XFONT_WARN_AVAR2_IGNORED;
    }

    // HVAR. Everything xfont_advances reads is validated here, so it only has to range check indices
    if (f->num_axes > 0)
    {
        if (!hvar)
            return XFONT_ERR_VARIABLE_NO_HVAR;
        const uint64_t end = (uint64_t)hvar + hvar_len;
        if (hvar_len < 20)
            return XFONT_ERR_TRUNCATED;

        const uint64_t store = hvar + (uint64_t)xfont__u32(d + hvar + 4);
        if (store + 8 > end)
            return XFONT_ERR_TRUNCATED;
        const uint32_t store_format = xfont__u16(d + store);
        if (store_format != 1)
            return XFONT_ERR_BAD_TABLE;
        const uint64_t regions    = store + xfont__u32(d + store + 2);
        const uint32_t data_count = xfont__u16(d + store + 6);
        if (store + 8 + 4 * (uint64_t)data_count > end || regions + 4 > end)
            return XFONT_ERR_TRUNCATED;

        const uint32_t region_axes  = xfont__u16(d + regions);
        const uint32_t region_count = xfont__u16(d + regions + 2);
        if (region_axes != (uint32_t)f->num_axes)
            return XFONT_ERR_BAD_TABLE;
        if (region_count > XFONT_MAX_REGIONS)
            return XFONT_ERR_TOO_MANY_REGIONS;
        if (regions + 4 + 6 * (uint64_t)region_count * region_axes > end)
            return XFONT_ERR_TRUNCATED;

        for (uint32_t i = 0; i < data_count; i++)
        {
            const uint64_t vd = store + xfont__u32(d + store + 8 + 4 * i);
            if (vd + 6 > end)
                return XFONT_ERR_TRUNCATED;
            const uint32_t item_count = xfont__u16(d + vd);
            const uint32_t word_raw   = xfont__u16(d + vd + 2);
            const uint32_t num_ri     = xfont__u16(d + vd + 4);
            const uint32_t words      = word_raw & 0x7fff;
            const uint32_t row_size   = (words + num_ri) * ((word_raw & 0x8000) ? 2 : 1);
            if (words > num_ri)
                return XFONT_ERR_BAD_TABLE;
            if (vd + 6 + 2 * (uint64_t)num_ri + (uint64_t)item_count * row_size > end)
                return XFONT_ERR_TRUNCATED;
            for (uint32_t k = 0; k < num_ri; k++)
            {
                const uint32_t region = xfont__u16(d + vd + 6 + 2 * k);
                if (region >= region_count)
                    return XFONT_ERR_BAD_TABLE;
            }
        }

        const uint32_t map_offset = xfont__u32(d + hvar + 8);
        if (map_offset)
        {
            const uint64_t map = hvar + (uint64_t)map_offset;
            if (map + 4 > end)
                return XFONT_ERR_TRUNCATED;
            const uint32_t format     = d[map];
            const uint32_t entry_size = ((d[map + 1] >> 4) & 3) + 1;
            uint64_t       count = 0, entries = 0;
            if (format == 0)
                count = xfont__u16(d + map + 2), entries = map + 4;
            else if (format == 1 && map + 6 <= end)
                count = xfont__u32(d + map + 2), entries = map + 6;
            else
                return XFONT_ERR_BAD_TABLE;
            if (count == 0)
                return XFONT_ERR_BAD_TABLE;
            if (entries + count * entry_size > end)
                return XFONT_ERR_TRUNCATED;
            f->hvar_map = (uint32_t)map;
        }
        f->hvar_store = (uint32_t)store;
    }

    // gvar. Required for variable fonts, like HVAR. The header, shared tuples & per glyph offsets are validated here,
    // so xfont_outline only checks each glyph's own variation data as it reads it
    if (f->num_axes > 0)
    {
        if (!f->gvar)
            return XFONT_ERR_VARIABLE_NO_GVAR;
        if (gvar_len < 20)
            return XFONT_ERR_TRUNCATED;
        const uint8_t* gv           = d + f->gvar;
        const uint32_t major        = xfont__u16(gv);
        const uint32_t axis_count   = xfont__u16(gv + 4);
        const uint32_t shared_count = xfont__u16(gv + 6);
        const uint32_t shared_off   = xfont__u32(gv + 8);
        const uint32_t glyph_count  = xfont__u16(gv + 12);
        const uint32_t long_offsets = xfont__u16(gv + 14) & 1;
        const uint32_t data_off     = xfont__u32(gv + 16);
        if (major != 1 || axis_count != (uint32_t)f->num_axes)
            return XFONT_ERR_BAD_TABLE;
        if ((uint64_t)shared_off + 2ull * shared_count * axis_count > gvar_len)
            return XFONT_ERR_TRUNCATED;
        if (20 + ((uint64_t)glyph_count + 1) * (long_offsets ? 4 : 2) > gvar_len)
            return XFONT_ERR_TRUNCATED;
        uint64_t prev = 0;
        for (uint32_t g = 0; g <= glyph_count; g++)
        {
            const uint64_t off = long_offsets ? xfont__u32(gv + 20 + 4 * g) : 2u * xfont__u16(gv + 20 + 2 * g);
            if (off < prev)
                return XFONT_ERR_BAD_TABLE;
            prev = off;
        }
        if (data_off + prev > gvar_len)
            return XFONT_ERR_TRUNCATED;
    }
    else
        f->gvar = 0; // Nothing to vary

    // Outline memory, now that we know whether gvar working memory is needed
    {
        const size_t outline_mem = xfont_outline_mem_size(f);
        if (outline_mem > XFONT_MAX_OUTLINE_MEM)
            return XFONT_ERR_OUTLINE_MEM;
    }

    // cmap pages
    {
        uint8_t blocks[16];
        int     num_blocks   = 0;
        blocks[num_blocks++] = 0x00;
        blocks[num_blocks++] = 0x20;
        if (scripts & XFONT_SCRIPT_LATIN)
            blocks[num_blocks++] = 0x01, blocks[num_blocks++] = 0x02;
        if (scripts & XFONT_SCRIPT_GREEK)
            blocks[num_blocks++] = 0x03;
        if (scripts & XFONT_SCRIPT_CYRILLIC)
            blocks[num_blocks++] = 0x04;
        if (scripts & XFONT_SCRIPT_SYMBOLS)
            blocks[num_blocks++] = 0x21, blocks[num_blocks++] = 0x22;

        // Pages are filled by walking each segment that overlaps the block once. That only matches xfont__cmap_search
        // when segment ends are sorted, which the spec requires. Fonts with unsorted ends fall back to searching per
        // codepoint, so the pages & the fallback always agree
        const uint8_t* cm       = d + f->cmap;
        const int      is_fmt4  = f->cmap_format == 4;
        const uint32_t num_segs = is_fmt4 ? xfont__u16(cm + 6) / 2 : xfont__u32(cm + 12);
        const uint32_t seg_ends = is_fmt4 ? 14 : 16 + 4; // Offsets from cm
        int            sorted   = 1;
        {
            uint32_t prev_end = 0;
            for (uint32_t s = 0; s < num_segs && sorted; s++)
            {
                const uint32_t end = is_fmt4 ? xfont__u16(cm + seg_ends + 2 * s) : xfont__u32(cm + seg_ends + 12 * s);
                sorted             = end >= prev_end;
                prev_end           = end;
            }
        }

        for (int b = 0; b < num_blocks; b++)
        {
            const uint32_t block = blocks[b];
            if (f->num_pages == XFONT_MAX_PAGES)
            {
                warning = XFONT_WARN_PAGES_FULL;
                break;
            }
            uint16_t* page = f->pages[f->num_pages];
            uint32_t  any  = 0;
            if (!sorted)
            {
                for (uint32_t i = 0; i < 256; i++)
                {
                    page[i]  = xfont__cmap_search(f, block << 8 | i);
                    any     |= page[i];
                }
            }
            else
            {
                memset(page, 0, sizeof(f->pages[0]));
                const uint32_t lo_cp = block << 8;
                const uint32_t hi_cp = lo_cp | 0xff;

                // First segment whose end >= lo_cp. Each segment owns the codepoints from its start (or just past the
                // previous segment's end) up to its own end
                uint32_t lo = 0, hi = num_segs;
                while (lo < hi)
                {
                    uint32_t mid = (lo + hi) / 2;
                    uint32_t end = is_fmt4 ? xfont__u16(cm + seg_ends + 2 * mid) : xfont__u32(cm + seg_ends + 12 * mid);
                    if (end < lo_cp)
                        lo = mid + 1;
                    else
                        hi = mid;
                }

                uint32_t next_cp = lo_cp; // Lowest codepoint no earlier segment owns
                for (uint32_t s = lo; s < num_segs; s++)
                {
                    const uint32_t seg_end =
                        is_fmt4 ? xfont__u16(cm + seg_ends + 2 * s) : xfont__u32(cm + seg_ends + 12 * s);
                    if (is_fmt4)
                    {
                        const uint32_t starts       = f->cmap + 14 + 2 * num_segs + 2;
                        const uint32_t deltas       = starts + 2 * num_segs;
                        const uint32_t ranges       = deltas + 2 * num_segs;
                        const uint32_t start        = xfont__u16(d + starts + 2 * s);
                        const uint16_t delta        = xfont__u16(d + deltas + 2 * s);
                        const uint32_t range_offset = xfont__u16(d + ranges + 2 * s);
                        const uint32_t first        = start > next_cp ? start : next_cp;
                        const uint32_t last         = seg_end < hi_cp ? seg_end : hi_cp;
                        for (uint32_t cp = first; cp <= last && range_offset != 0xffff; cp++) // 0xffff: no glyph
                        {
                            uint32_t g = 0;
                            if (range_offset == 0)
                                g = (cp + delta) & 0xffff;
                            else
                            {
                                uint32_t at = ranges + 2 * s + range_offset + 2 * (cp - start);
                                if ((uint64_t)at + 2 <= f->len)
                                    g = xfont__u16(d + at);
                                if (g)
                                    g = (g + delta) & 0xffff;
                            }
                            g                 = g < f->num_glyphs ? g : 0;
                            page[cp - lo_cp]  = (uint16_t)g;
                            any              |= g;
                        }
                    }
                    else
                    {
                        const uint8_t* group       = cm + 16 + 12 * s;
                        const uint32_t start       = xfont__u32(group);
                        const uint32_t start_glyph = xfont__u32(group + 8);
                        const uint32_t first       = start > next_cp ? start : next_cp;
                        const uint32_t last        = seg_end < hi_cp ? seg_end : hi_cp;
                        for (uint32_t cp = first; cp <= last; cp++)
                        {
                            uint32_t g        = start_glyph + (cp - start);
                            g                 = g < f->num_glyphs ? g : 0;
                            page[cp - lo_cp]  = (uint16_t)g;
                            any              |= g;
                        }
                    }
                    if (seg_end >= hi_cp)
                        break;
                    next_cp = seg_end + 1;
                }
            }
            if (any)
                f->page_of_block[block] = (uint8_t)f->num_pages++;
            else
                f->page_of_block[block] = XFONT_PAGE_EMPTY;
        }
    }
    return warning;
}

XFontStatus xfont_instance_init(const XFont* f, XFontInstance* inst, const XFontAxisValue* values, int num_values)
{
    memset(inst, 0, sizeof(*inst));
    XFontStatus    status = XFONT_OK;
    const uint8_t* d      = f->data;

    // Design coordinates, defaults first
    float design[XFONT_MAX_AXES];
    for (int i = 0; i < f->num_axes; i++)
        design[i] = f->axes[i].def;
    for (int v = 0; v < num_values; v++)
    {
        int found = 0;
        for (int i = 0; i < f->num_axes; i++)
        {
            if (f->axes[i].tag == values[v].tag)
            {
                design[i] = values[v].value;
                found     = 1;
            }
        }
        if (!found)
            status = XFONT_WARN_UNKNOWN_AXIS;
    }

    // Normalisation, from the spec's "Coordinate scales and normalization". The spec does this in 16.16 and ends with
    // an exact 2.14 value, which every implementation must agree on. We divide in double then round to 16.16, so the
    // only possible difference is the spec's own 16.16 rounding of the division. That's off by 1/65536 at most, before
    // the 2.14 rounding
    int32_t n16[XFONT_MAX_AXES]; // 16.16
    for (int i = 0; i < f->num_axes; i++)
    {
        const XFontAxis* a = &f->axes[i];
        double           c = design[i];
        c                  = c < a->min ? a->min : c > a->max ? a->max : c;
        double n           = 0;
        if (c < a->def)
            n = (c - a->def) / ((double)a->def - a->min);
        else if (c > a->def)
            n = (c - a->def) / ((double)a->max - a->def);
        n16[i] = (int32_t)floor(n * 65536.0 + 0.5);
    }

    // avar segment maps, piecewise linear between F2DOT14 pairs. Per the spec, a map missing the -1, 0 & 1 identity
    // pairs doesn't touch its axis, and pairs whose 'from' doesn't increase or whose 'to' decreases are skipped.
    // Input is already clamped to -1..1, so it always lands inside the map
    if (f->avar)
    {
        uint32_t p = f->avar + 8;
        for (int i = 0; i < f->num_axes; i++)
        {
            const uint32_t count  = xfont__u16(d + p);
            const uint8_t* pairs  = d + p + 2;
            p                    += 2 + 4 * count;

            int identities = 0;
            for (uint32_t j = 0; j < count; j++)
            {
                const int32_t from = xfont__s16(pairs + 4 * j), to = xfont__s16(pairs + 4 * j + 2);
                identities |= (from == -16384 && to == -16384) << 0 | (from == 0 && to == 0) << 1;
                identities |= (from == 16384 && to == 16384) << 2;
            }
            if (identities != 7)
                continue;

            const int32_t n         = n16[i];
            int32_t       prev_from = 0, prev_to = 0;
            for (uint32_t j = 0; j < count; j++)
            {
                const int32_t from = xfont__s16(pairs + 4 * j) * 4; // 2.14 to 16.16
                const int32_t to   = xfont__s16(pairs + 4 * j + 2) * 4;
                if (j > 0 && (from <= prev_from || to < prev_to))
                    continue;
                if (n == from)
                {
                    n16[i] = to;
                    break;
                }
                if (n < from && j > 0)
                {
                    const double t = (double)(n - prev_from) / (double)(from - prev_from);
                    n16[i]         = prev_to + (int32_t)floor((to - prev_to) * t + 0.5);
                    break;
                }
                prev_from = from, prev_to = to;
            }
            n16[i] = n16[i] < -0x10000 ? -0x10000 : n16[i] > 0x10000 ? 0x10000 : n16[i];
        }
    }

    // 16.16 to 2.14, as the spec says. Add 2, shift right by 2 (round to nearest, ties up)
    for (int i = 0; i < f->num_axes; i++)
        inst->coords[i] = (float)floor((n16[i] + 2) / 4.0) / 16384.0f;

    // HVAR region scalars. Each is the product of its axis scalars
    if (f->hvar_store)
    {
        const uint8_t* regions      = d + f->hvar_store + xfont__u32(d + f->hvar_store + 2);
        const uint32_t region_count = xfont__u16(regions + 2);
        for (uint32_t r = 0; r < region_count; r++)
        {
            const uint8_t* axes   = regions + 4 + 6 * r * (uint32_t)f->num_axes;
            float          scalar = 1;
            for (int j = 0; j < f->num_axes && scalar != 0; j++)
            {
                const float start  = xfont__s16(axes + 6 * j) / 16384.0f;
                const float peak   = xfont__s16(axes + 6 * j + 2) / 16384.0f;
                const float end    = xfont__s16(axes + 6 * j + 4) / 16384.0f;
                scalar            *= xfont__axis_scalar(start, peak, end, inst->coords[j]);
            }
            inst->region_scalars[r] = scalar;
        }
    }
    return status;
}

XFontResult xfont_codepoints_to_glyphs(const XFont* f, const uint32_t* codepoints, int n, uint16_t* glyphs, int cap)
{
    XFontResult res = {XFONT_OK, n, n};
    if (cap < n)
        res.status = XFONT_ERR_OUT_FULL, res.in_consumed = res.out_written = cap;

    for (int i = 0; i < res.out_written; i++)
    {
        const uint32_t cp   = codepoints[i];
        const uint32_t page = cp < 0x10000 ? f->page_of_block[cp >> 8] : XFONT_PAGE_NONE;
        uint16_t       g    = 0;
        if (page < XFONT_MAX_PAGES)
            g = f->pages[page][cp & 0xff];
        else if (page == XFONT_PAGE_NONE)
            g = xfont__cmap_search(f, cp);
        glyphs[i] = g;
    }
    return res;
}

XFontResult
xfont_advances(const XFont* f, const XFontInstance* inst, const uint16_t* glyphs, int n, float* advances, int cap)
{
    XFontResult res = {XFONT_OK, n, n};
    if (cap < n)
        res.status = XFONT_ERR_OUT_FULL, res.in_consumed = res.out_written = cap;

    const uint8_t* d    = f->data;
    const uint8_t* hmtx = d + f->hmtx;
    const uint32_t nh   = f->num_hmetrics;

    // HVAR only changes anything when an axis is off its default
    int use_hvar = 0;
    if (inst && f->hvar_store)
        for (int i = 0; i < f->num_axes; i++)
            use_hvar |= inst->coords[i] != 0;

    // HVAR's mapping & store headers. Read once per batch
    const uint8_t* store      = d + f->hvar_store;
    const uint32_t data_count = use_hvar ? xfont__u16(store + 6) : 0;
    const uint8_t* map        = d + f->hvar_map;
    uint32_t       map_count = 0, entry_size = 0, inner_bits = 0;
    const uint8_t* entries = NULL;
    if (use_hvar && f->hvar_map)
    {
        entry_size = ((map[1] >> 4) & 3) + 1;
        inner_bits = (map[1] & 0x0f) + 1;
        map_count  = map[0] == 0 ? xfont__u16(map + 2) : xfont__u32(map + 2);
        entries    = map + (map[0] == 0 ? 4 : 6);
    }

    for (int i = 0; i < res.out_written; i++)
    {
        const uint32_t g = glyphs[i];
        if (g >= f->num_glyphs)
        {
            advances[i] = 0;
            continue;
        }
        float adv = xfont__u16(hmtx + 4 * (g < nh ? g : nh - 1));

        if (use_hvar)
        {
            uint32_t outer = 0, inner = g;
            if (entries)
            {
                const uint8_t* e     = entries + entry_size * (g < map_count ? g : map_count - 1);
                uint32_t       entry = 0;
                for (uint32_t b = 0; b < entry_size; b++)
                    entry = entry << 8 | e[b];
                inner = entry & ((1u << inner_bits) - 1);
                outer = entry >> inner_bits;
            }
            if (outer < data_count)
            {
                const uint8_t* vd         = store + xfont__u32(store + 8 + 4 * outer);
                const uint32_t item_count = xfont__u16(vd);
                if (inner < item_count)
                {
                    const uint32_t word_raw  = xfont__u16(vd + 2);
                    const uint32_t num_ri    = xfont__u16(vd + 4);
                    const uint32_t words     = word_raw & 0x7fff;
                    const int      long_rows = (word_raw & 0x8000) != 0;
                    const uint8_t* ri        = vd + 6;
                    const uint8_t* row       = ri + 2 * num_ri + inner * (words + num_ri) * (long_rows ? 2 : 1);

                    float acc = 0;
                    for (uint32_t k = 0; k < num_ri; k++)
                    {
                        int32_t delta;
                        if (long_rows)
                        {
                            if (k < words)
                                delta = xfont__s32(row), row += 4;
                            else
                                delta = xfont__s16(row), row += 2;
                        }
                        else
                        {
                            if (k < words)
                                delta = xfont__s16(row), row += 2;
                            else
                                delta = (int8_t)row[0], row += 1;
                        }
                        acc += (float)delta * inst->region_scalars[xfont__u16(ri + 2 * k)];
                    }
                    adv += acc;
                }
            }
        }
        advances[i] = adv;
    }
    return res;
}

// ---- Outlines ----
//
// xfont_outline makes two passes over the glyph (and its components if it's a composite):
// 1. xfont__measure adds up points, contours and the peak working memory needed, so we can check your memory once
//    before writing anything
// 2. xfont__load decodes points into TrueType form (points, on-curve flags, contour ends) and applies gvar to each
//    simple glyph and each composite's component offsets. Working memory is a stack inside your memory
// Then the points are shifted to the origin and converted to quadratic segments

typedef struct XFontMeasure
{
    uint32_t points, contours;
    uint32_t visits; // Glyphs visited, so a malicious composite tree can't take forever
    size_t   peak;   // Most stack bytes in use at once
} XFontMeasure;

typedef struct XFontLoad
{
    const XFont*         f;
    const XFontInstance* inst;
    int                  vary;

    // The glyph in TrueType form. 'cap' leaves room for 4 phantom points after the last glyph loaded
    float*    x;
    float*    y;
    uint8_t*  on; // Simple glyph flags while decoding, then 1 for on-curve
    uint16_t* ends;
    uint32_t  n, cap, nc, cap_c;

    uint8_t* sp; // Working memory, used as a stack
    uint8_t* stack_end;
} XFontLoad;

// Where a glyph's data is in the file. Returns 0 if its loca offsets are invalid
static int xfont__glyph_range(const XFont* f, uint32_t glyph, uint32_t* start, uint32_t* end)
{
    const uint8_t* loca = f->data + f->loca;
    uint32_t       s, e;
    if (f->loca_long)
        s = xfont__u32(loca + 4 * glyph), e = xfont__u32(loca + 4 * glyph + 4);
    else
        s = 2u * xfont__u16(loca + 2 * glyph), e = 2u * xfont__u16(loca + 2 * glyph + 2);
    if (s > e || e > f->glyf_len)
        return 0;
    *start = f->glyf + s;
    *end   = f->glyf + e;
    return 1;
}

static XFontStatus xfont__measure(const XFont* f, int vary, uint32_t glyph, int depth, size_t stack, XFontMeasure* m)
{
    const uint8_t* d = f->data;
    uint32_t       s = 0, e = 0;
    const int      ok = glyph < f->num_glyphs && xfont__glyph_range(f, glyph, &s, &e);
    if (!ok || ++m->visits > 0xffff)
        return XFONT_ERR_BAD_GLYPH;
    if (s == e)
        return XFONT_OK; // Empty
    if (e - s < 10)
        return XFONT_ERR_BAD_GLYPH;

    const int nc = xfont__s16(d + s);
    if (nc >= 0)
    {
        if (nc == 0)
            return XFONT_OK;
        if (s + 10 + 2 * (uint32_t)nc > e)
            return XFONT_ERR_BAD_GLYPH;
        const uint32_t n  = xfont__u16(d + s + 10 + 2 * (nc - 1)) + 1u;
        m->points        += n;
        m->contours      += (uint32_t)nc;
        if (m->points > 0xffff || m->contours > 0xffff)
            return XFONT_ERR_OUTLINE_TOO_BIG;
        const size_t need = stack + (vary ? xfont__gvar_bytes(n) : 0);
        m->peak           = need > m->peak ? need : m->peak;
        return XFONT_OK;
    }

    if (depth >= XFONT_MAX_COMPONENT_DEPTH)
        return XFONT_ERR_BAD_GLYPH;
    uint32_t k = 0;
    {
        uint32_t p = s + 10, flags = 0x20;
        for (; flags & 0x20; k++) // MORE_COMPONENTS
        {
            if (p + 4 > e)
                return XFONT_ERR_BAD_GLYPH;
            flags  = xfont__u16(d + p);
            p     += xfont__component_size(flags);
            if (p > e)
                return XFONT_ERR_BAD_GLYPH;
        }
    }
    const size_t here = stack + xfont__comp_bytes(k);
    {
        const size_t need = here + (vary ? xfont__gvar_bytes(k) : 0);
        m->peak           = need > m->peak ? need : m->peak;
    }
    uint32_t p = s + 10;
    for (uint32_t i = 0; i < k; i++)
    {
        const uint32_t    flags  = xfont__u16(d + p);
        const uint32_t    child  = xfont__u16(d + p + 2);
        const XFontStatus status = xfont__measure(f, vary, child, depth + 1, here, m);
        if (status < 0)
            return status;
        p += xfont__component_size(flags);
    }
    return XFONT_OK;
}

// Reads packed point numbers. Returns how many were read into 'pts', -1 for "all points", or -2 if they're invalid
static int32_t xfont__unpack_points(const uint8_t** pp, const uint8_t* end, uint16_t* pts, uint32_t cap)
{
    const uint8_t* p = *pp;
    if (p >= end)
        return -2;
    uint32_t count = *p++;
    if (count == 0)
    {
        *pp = p;
        return -1;
    }
    if (count & 0x80)
    {
        if (p >= end)
            return -2;
        count = (count & 0x7f) << 8 | *p++;
    }
    if (count > cap)
        return -2;
    uint32_t i = 0, v = 0;
    while (i < count)
    {
        if (p >= end)
            return -2;
        const uint32_t control = *p++;
        const uint32_t run     = (control & 0x7f) + 1;
        const uint32_t size    = (control & 0x80) ? 2 : 1; // POINTS_ARE_WORDS
        if ((size_t)(end - p) < run * size)
            return -2;
        for (uint32_t r = 0; r < run; r++, p += size)
        {
            v += size == 2 ? xfont__u16(p) : *p; // Each is an increase on the last
            if (i < count)
                pts[i++] = (uint16_t)v;
        }
    }
    *pp = p;
    return (int32_t)count;
}

// Reads 'count' packed deltas. Delta i is for point pts[i], or point i when pts is NULL. Writes it to out[point] and
// marks the point touched, unless the point is past 'limit'. Returns 0 for invalid data
static int xfont__unpack_deltas(
    const uint8_t** pp,
    const uint8_t*  end,
    uint32_t        count,
    const uint16_t* pts,
    uint32_t        limit,
    float*          out,
    uint8_t*        touched)
{
    const uint8_t* p = *pp;
    uint32_t       i = 0;
    while (i < count)
    {
        if (p >= end)
            return 0;
        const uint32_t control = *p++;
        const uint32_t run     = (control & 0x3f) + 1;
        const uint32_t size    = (control & 0x80) ? 0 : (control & 0x40) ? 2 : 1; // DELTAS_ARE_ZERO, DELTAS_ARE_WORDS
        if ((size_t)(end - p) < run * size)
            return 0;
        for (uint32_t r = 0; r < run; r++, p += size)
        {
            if (i >= count)
                continue;
            const float    v  = size == 0 ? 0.0f : size == 2 ? (float)xfont__s16(p) : (float)(int8_t)p[0];
            const uint32_t pt = pts ? pts[i] : i;
            i++;
            if (pt < limit)
            {
                out[pt]     = v;
                touched[pt] = 1;
            }
        }
    }
    *pp = p;
    return 1;
}

// The spec's inferred delta for an untouched point at coordinate c, between touched points at c1 and c2 with deltas
// d1 and d2
static inline float xfont__iup(float c, float c1, float d1, float c2, float d2)
{
    if (c1 == c2)
        return d1 == d2 ? d1 : 0;
    if (c1 > c2)
    {
        float t = c1;
        c1 = c2, c2 = t;
        t  = d1;
        d1 = d2, d2 = t;
    }
    if (c <= c1)
        return d1;
    if (c >= c2)
        return d2;
    return d1 + (c - c1) * (d2 - d1) / (c2 - c1);
}

// Applies gvar to m points + 4 phantom points, px[0..m+3] and py[0..m+3]. For simple glyphs, 'ends' are contour ends
// relative to px, and untouched points get inferred deltas (IUP). For composites 'ends' is NULL, the points are
// component offsets, and there's no IUP
static XFontStatus xfont__apply_gvar(
    XFontLoad*      L,
    uint32_t        glyph,
    uint32_t        m,
    float*          px,
    float*          py,
    const uint16_t* ends,
    uint32_t        num_contours,
    uint32_t        ends_base)
{
    const XFont*   f     = L->f;
    const uint8_t* gv    = f->data + f->gvar;
    const uint32_t total = m + 4;
    const uint32_t axes  = (uint32_t)f->num_axes;

    if ((size_t)(L->stack_end - L->sp) < xfont__gvar_bytes(m))
        return XFONT_ERR_OUTLINE_TOO_BIG;

    const uint32_t glyph_count = xfont__u16(gv + 12);
    if (glyph >= glyph_count)
        return XFONT_OK;
    const uint32_t long_offsets = xfont__u16(gv + 14) & 1;
    const uint8_t* data_array   = gv + xfont__u32(gv + 16);
    uint32_t       o0, o1;
    if (long_offsets)
        o0 = xfont__u32(gv + 20 + 4 * glyph), o1 = xfont__u32(gv + 24 + 4 * glyph);
    else
        o0 = 2u * xfont__u16(gv + 20 + 2 * glyph), o1 = 2u * xfont__u16(gv + 22 + 2 * glyph);
    if (o0 == o1)
        return XFONT_OK; // No variations for this glyph
    const uint8_t* g_start = data_array + o0;
    const uint8_t* gv_end  = data_array + o1; // Within gvar: checked by xfont_init
    if (gv_end - g_start < 4)
        return XFONT_ERR_BAD_GLYPH;

    // Working memory
    uint8_t* const top      = L->sp;
    float*         ox       = (float*)L->sp;
    float*         oy       = ox + xfont__al(4 * (size_t)total) / 4;
    float*         dx       = oy + xfont__al(4 * (size_t)total) / 4;
    float*         dy       = dx + xfont__al(4 * (size_t)total) / 4;
    uint8_t*       touched  = (uint8_t*)(dy + xfont__al(4 * (size_t)total) / 4);
    uint16_t*      pts      = (uint16_t*)(touched + xfont__al(total));
    uint16_t*      shared   = pts + xfont__al(2 * (size_t)total) / 2;
    L->sp                  += xfont__gvar_bytes(m);
    memcpy(ox, px, 4 * (size_t)total);
    memcpy(oy, py, 4 * (size_t)total);

    XFontStatus    status      = XFONT_OK;
    const uint32_t header      = xfont__u16(g_start);
    const uint32_t tuple_count = header & 0x0fff;
    const uint8_t* tuple       = g_start + 4;
    const uint8_t* data        = g_start + xfont__u16(g_start + 2);
    int32_t        num_shared  = -1;
    if (data > gv_end)
        status = XFONT_ERR_BAD_GLYPH;
    if (status == XFONT_OK && (header & 0x8000)) // SHARED_POINT_NUMBERS
    {
        num_shared = xfont__unpack_points(&data, gv_end, shared, total);
        if (num_shared == -2)
            status = XFONT_ERR_BAD_GLYPH;
    }

    for (uint32_t t = 0; t < tuple_count && status == XFONT_OK; t++)
    {
        if (gv_end - tuple < 4)
        {
            status = XFONT_ERR_BAD_GLYPH;
            break;
        }
        const uint32_t data_size  = xfont__u16(tuple);
        const uint32_t index      = xfont__u16(tuple + 2);
        tuple                    += 4;

        const uint8_t* peaks = NULL;
        if (index & 0x8000) // EMBEDDED_PEAK_TUPLE
        {
            peaks  = tuple;
            tuple += 2 * axes;
        }
        else
        {
            const uint32_t shared_index = index & 0x0fff;
            if (shared_index >= xfont__u16(gv + 6))
            {
                status = XFONT_ERR_BAD_GLYPH;
                break;
            }
            peaks = gv + xfont__u32(gv + 8) + 2 * axes * shared_index;
        }
        const uint8_t* starts = NULL;
        if (index & 0x4000) // INTERMEDIATE_REGION
        {
            starts  = tuple;
            tuple  += 4 * axes;
        }
        if (tuple > gv_end || (size_t)(gv_end - data) < data_size)
        {
            status = XFONT_ERR_BAD_GLYPH;
            break;
        }
        const uint8_t* p     = data;
        const uint8_t* p_end = data + data_size;
        data                 = p_end;

        float scalar = 1;
        for (uint32_t a = 0; a < axes && scalar != 0; a++)
        {
            const float peak  = xfont__s16(peaks + 2 * a) / 16384.0f;
            float       start = peak < 0 ? peak : 0, end = peak > 0 ? peak : 0;
            if (starts)
            {
                start = xfont__s16(starts + 2 * a) / 16384.0f;
                end   = xfont__s16(starts + 2 * axes + 2 * a) / 16384.0f;
            }
            scalar *= xfont__axis_scalar(start, peak, end, L->inst->coords[a]);
        }
        if (scalar == 0)
            continue;

        const uint16_t* list  = shared;
        int32_t         count = num_shared;
        if (index & 0x2000) // PRIVATE_POINT_NUMBERS
        {
            list  = pts;
            count = xfont__unpack_points(&p, p_end, pts, total);
        }
        if (count == -2)
        {
            status = XFONT_ERR_BAD_GLYPH;
            break;
        }
        const int all = count == -1;
        if (all)
            count = (int32_t)total, list = NULL;

        memset(touched, 0, total);
        const int ok_x = xfont__unpack_deltas(&p, p_end, (uint32_t)count, list, total, dx, touched);
        const int ok_y = ok_x && xfont__unpack_deltas(&p, p_end, (uint32_t)count, list, total, dy, touched);
        if (!ok_y)
        {
            status = XFONT_ERR_BAD_GLYPH;
            break;
        }

        // IUP. Untouched points in a contour with touched points get deltas inferred from the nearest touched points
        // either side (wrapping around), using the default coordinates. Inferred points are marked 2
        for (uint32_t c = 0; ends && !all && c < num_contours; c++)
        {
            const uint32_t s     = c ? ends[c - 1] - ends_base + 1u : 0;
            const uint32_t e     = ends[c] - ends_base;
            uint32_t       first = s;
            while (first <= e && touched[first] != 1)
                first++;
            if (first > e)
                continue;
            uint32_t r1 = first;
            do
            {
                uint32_t r2 = r1 == e ? s : r1 + 1;
                while (touched[r2] != 1)
                    r2 = r2 == e ? s : r2 + 1;
                for (uint32_t i = r1 == e ? s : r1 + 1; i != r2; i = i == e ? s : i + 1)
                {
                    dx[i]      = xfont__iup(ox[i], ox[r1], dx[r1], ox[r2], dx[r2]);
                    dy[i]      = xfont__iup(oy[i], oy[r1], dy[r1], oy[r2], dy[r2]);
                    touched[i] = 2;
                }
                r1 = r2;
            }
            while (r1 != first);
        }

        for (uint32_t i = 0; i < total; i++)
        {
            if (touched[i])
            {
                px[i] += scalar * dx[i];
                py[i] += scalar * dy[i];
            }
        }
    }
    L->sp = top;
    return status;
}

// Appends the glyph's points to L in TrueType form. Sets *pp1x to its varied left phantom point, ie. the origin
static XFontStatus xfont__load(XFontLoad* L, uint32_t glyph, int depth, float* pp1x)
{
    const XFont*   f = L->f;
    const uint8_t* d = f->data;
    *pp1x            = 0;
    uint32_t  s = 0, e = 0;
    const int ok = glyph < f->num_glyphs && xfont__glyph_range(f, glyph, &s, &e);
    if (!ok)
        return XFONT_ERR_BAD_GLYPH;
    if (s == e)
        return XFONT_OK;
    if (e - s < 10)
        return XFONT_ERR_BAD_GLYPH;

    // Phantom points. pp1 = (xMin - lsb, 0), pp2 = pp1 + (advance, 0). We don't use the vertical ones (pp3, pp4)
    float pp1, adv;
    {
        const uint32_t nh   = f->num_hmetrics;
        const uint8_t* hmtx = d + f->hmtx;
        int            lsb  = 0;
        if (glyph < nh)
            lsb = xfont__s16(hmtx + 4 * glyph + 2);
        else if (4 * nh + 2 * (glyph - nh) + 2 <= f->hmtx_len)
            lsb = xfont__s16(hmtx + 4 * nh + 2 * (glyph - nh));
        pp1 = (float)(xfont__s16(d + s + 2) - lsb);
        adv = (float)xfont__u16(hmtx + 4 * (glyph < nh ? glyph : nh - 1));
    }

    const int nc = xfont__s16(d + s);
    if (nc >= 0)
    {
        // Simple glyph
        if (nc == 0)
            return XFONT_OK;
        const uint32_t base = L->n;
        uint32_t       p    = s + 10;
        if (p + 2 * (uint32_t)nc + 2 > e)
            return XFONT_ERR_BAD_GLYPH;
        if (L->nc + (uint32_t)nc > L->cap_c)
            return XFONT_ERR_OUTLINE_TOO_BIG;
        int32_t prev = -1;
        for (int i = 0; i < nc; i++, p += 2)
        {
            const int32_t end = xfont__u16(d + p);
            if (end <= prev)
                return XFONT_ERR_BAD_GLYPH;
            L->ends[L->nc + i] = (uint16_t)(base + end);
            prev               = end;
        }
        const uint32_t n = (uint32_t)prev + 1;
        if (base + n + 4 > L->cap)
            return XFONT_ERR_OUTLINE_TOO_BIG;
        p += 2 + xfont__u16(d + p); // Skip instructions
        if (p > e)
            return XFONT_ERR_BAD_GLYPH;

        // Flags, with repeats
        uint8_t* fl = L->on + base;
        for (uint32_t i = 0; i < n; i++)
        {
            if (p >= e)
                return XFONT_ERR_BAD_GLYPH;
            const uint8_t flag = d[p++];
            fl[i]              = flag;
            if (flag & 0x08) // REPEAT_FLAG
            {
                if (p >= e)
                    return XFONT_ERR_BAD_GLYPH;
                for (uint32_t r = d[p++]; r > 0 && i + 1 < n; r--)
                    fl[++i] = flag;
            }
        }
        // Coordinates, x then y, each a delta from the previous point. SHORT means one byte, with the other flag as
        // its sign. Otherwise the other flag means "same as before", else it's a signed 16 bit delta
        for (int axis = 0; axis < 2; axis++)
        {
            const uint8_t short_bit = axis ? 0x04 : 0x02;
            const uint8_t same_bit  = axis ? 0x20 : 0x10;
            float*        out       = (axis ? L->y : L->x) + base;
            int32_t       v         = 0;
            for (uint32_t i = 0; i < n; i++)
            {
                if (fl[i] & short_bit)
                {
                    if (p >= e)
                        return XFONT_ERR_BAD_GLYPH;
                    v += (fl[i] & same_bit) ? d[p] : -(int32_t)d[p];
                    p++;
                }
                else if (!(fl[i] & same_bit))
                {
                    if (p + 2 > e)
                        return XFONT_ERR_BAD_GLYPH;
                    v += xfont__s16(d + p);
                    p += 2;
                }
                out[i] = (float)v;
            }
        }
        for (uint32_t i = 0; i < n; i++)
            fl[i] &= 1; // ON_CURVE_POINT

        // Phantom points sit after the glyph's points while gvar runs. Later glyphs overwrite them
        L->x[base + n] = pp1, L->y[base + n] = 0;
        L->x[base + n + 1] = pp1 + adv, L->y[base + n + 1] = 0;
        L->x[base + n + 2] = L->y[base + n + 2] = L->x[base + n + 3] = L->y[base + n + 3] = 0;
        if (L->vary)
        {
            const XFontStatus status =
                xfont__apply_gvar(L, glyph, n, L->x + base, L->y + base, L->ends + L->nc, (uint32_t)nc, base);
            if (status < 0)
                return status;
        }
        *pp1x  = L->x[base + n];
        L->n  += n;
        L->nc += (uint32_t)nc;
        return XFONT_OK;
    }

    // Composite glyph
    if (depth >= XFONT_MAX_COMPONENT_DEPTH)
        return XFONT_ERR_BAD_GLYPH;
    uint32_t k = 0;
    {
        uint32_t p = s + 10, flags = 0x20;
        for (; flags & 0x20; k++) // MORE_COMPONENTS
        {
            if (p + 4 > e)
                return XFONT_ERR_BAD_GLYPH;
            flags  = xfont__u16(d + p);
            p     += xfont__component_size(flags);
            if (p > e)
                return XFONT_ERR_BAD_GLYPH;
        }
    }
    if ((size_t)(L->stack_end - L->sp) < xfont__comp_bytes(k))
        return XFONT_ERR_OUTLINE_TOO_BIG;
    uint8_t* const top  = L->sp;
    float*         px   = (float*)L->sp; // Component offsets (ARGS_ARE_XY_VALUES), then the phantom points
    float*         py   = px + xfont__al(4 * ((size_t)k + 4)) / 4;
    L->sp              += xfont__comp_bytes(k);

    {
        uint32_t p = s + 10;
        for (uint32_t i = 0; i < k; i++)
        {
            const uint32_t flags = xfont__u16(d + p);
            px[i] = py[i] = 0;
            if (flags & 0x0002) // ARGS_ARE_XY_VALUES: signed offsets
            {
                px[i] = (flags & 0x0001) ? (float)xfont__s16(d + p + 4) : (float)(int8_t)d[p + 4];
                py[i] = (flags & 0x0001) ? (float)xfont__s16(d + p + 6) : (float)(int8_t)d[p + 5];
            }
            p += xfont__component_size(flags);
        }
        px[k] = pp1, py[k] = 0;
        px[k + 1] = pp1 + adv, py[k + 1] = 0;
        px[k + 2] = py[k + 2] = px[k + 3] = py[k + 3] = 0;
    }
    XFontStatus status = XFONT_OK;
    if (L->vary)
        status = xfont__apply_gvar(L, glyph, k, px, py, NULL, 0, 0);

    const uint32_t first = L->n; // This composite's first point, for point-matched components
    *pp1x                = px[k];
    uint32_t p           = s + 10;
    for (uint32_t i = 0; i < k && status == XFONT_OK; i++)
    {
        const uint32_t flags = xfont__u16(d + p);
        const uint32_t child = xfont__u16(d + p + 2);
        uint32_t       q     = p + 4;
        uint32_t       arg1, arg2;
        if (flags & 0x0001)
            arg1 = xfont__u16(d + q), arg2 = xfont__u16(d + q + 2), q += 4;
        else
            arg1 = d[q], arg2 = d[q + 1], q += 2;
        // 2x2 transform, F2DOT14: x' = a x + c y, y' = b x + d y
        float a = 1, b = 0, c = 0, dd = 1;
        int   have_transform = 1;
        if (flags & 0x0008) // WE_HAVE_A_SCALE
            a = dd = xfont__s16(d + q) / 16384.0f;
        else if (flags & 0x0040) // WE_HAVE_AN_X_AND_Y_SCALE
            a = xfont__s16(d + q) / 16384.0f, dd = xfont__s16(d + q + 2) / 16384.0f;
        else if (flags & 0x0080) // WE_HAVE_A_TWO_BY_TWO
        {
            a  = xfont__s16(d + q) / 16384.0f;
            b  = xfont__s16(d + q + 2) / 16384.0f;
            c  = xfont__s16(d + q + 4) / 16384.0f;
            dd = xfont__s16(d + q + 6) / 16384.0f;
        }
        else
            have_transform = 0;
        p += xfont__component_size(flags);

        const uint32_t base     = L->n;
        float          child_pp = 0;
        status                  = xfont__load(L, child, depth + 1, &child_pp);
        if (status < 0)
            break;
        if (flags & 0x0200) // USE_MY_METRICS: the composite takes this component's metrics, so its origin
            *pp1x = child_pp;

        for (uint32_t j = base; have_transform && j < L->n; j++)
        {
            const float x0 = L->x[j], y0 = L->y[j];
            L->x[j] = a * x0 + c * y0;
            L->y[j] = b * x0 + dd * y0;
        }

        float off_x, off_y;
        if (flags & 0x0002) // ARGS_ARE_XY_VALUES
        {
            off_x = px[i], off_y = py[i];
            // Offsets aren't transformed unless SCALED_COMPONENT_OFFSET is set. That's the spec's recommended default
            if (have_transform && (flags & 0x0800) && !(flags & 0x1000))
            {
                const float x0 = off_x;
                off_x          = a * x0 + c * off_y;
                off_y          = b * x0 + dd * off_y;
            }
        }
        else
        {
            // Point matching. Move the component so its point arg2 lands on the composite's point arg1
            if (first + arg1 >= base || base + arg2 >= L->n)
            {
                status = XFONT_ERR_BAD_GLYPH;
                break;
            }
            off_x = L->x[first + arg1] - L->x[base + arg2];
            off_y = L->y[first + arg1] - L->y[base + arg2];
        }
        for (uint32_t j = base; (off_x != 0 || off_y != 0) && j < L->n; j++)
            L->x[j] += off_x, L->y[j] += off_y;
    }
    L->sp = top;
    return status;
}

size_t xfont_outline_mem_size(const XFont* f)
{
    const uint8_t* maxp          = f->data + f->maxp;
    const uint32_t max_points    = xfont__u16(maxp + 6);
    const uint32_t max_contours  = xfont__u16(maxp + 8);
    const uint32_t comp_points   = xfont__u16(maxp + 10);
    const uint32_t comp_contours = xfont__u16(maxp + 12);
    const uint32_t comp_elements = xfont__u16(maxp + 28);
    uint32_t       depth         = xfont__u16(maxp + 30);
    depth                        = depth > XFONT_MAX_COMPONENT_DEPTH ? XFONT_MAX_COMPONENT_DEPTH : depth;
    depth                        = comp_elements && !depth ? 1 : depth;

    const uint32_t points   = max_points > comp_points ? max_points : comp_points;
    const uint32_t contours = max_contours > comp_contours ? max_contours : comp_contours;
    size_t         stack    = depth * xfont__comp_bytes(comp_elements);
    if (f->gvar)
    {
        const size_t simple = xfont__gvar_bytes(max_points), comp = xfont__gvar_bytes(comp_elements);
        stack += simple > comp ? simple : comp;
    }
    return xfont__outline_bytes(points, contours, stack);
}

XFontStatus xfont_outline(
    const XFont*         f,
    const XFontInstance* inst,
    uint16_t             glyph,
    void*                mem,
    size_t               mem_len,
    XFontGlyphOutline*   out)
{
    memset(out, 0, sizeof(*out));
    if (glyph >= f->num_glyphs)
        return XFONT_OK;
    int vary = 0;
    for (int i = 0; inst && f->gvar && i < f->num_axes; i++)
        vary |= inst->coords[i] != 0;

    XFontMeasure m      = {0};
    XFontStatus  status = xfont__measure(f, vary, glyph, 0, 0, &m);
    if (status < 0)
        return status;
    if (m.points == 0)
        return XFONT_OK;
    if (2 * m.points + m.contours > 0xffff) // Output contour ends are 16-bit
        return XFONT_ERR_OUTLINE_TOO_BIG;
    const size_t need = xfont__outline_bytes(m.points, m.contours, m.peak);
    if (need > mem_len)
        return XFONT_ERR_OUTLINE_TOO_BIG;

    // Carve up the memory the same way xfont__outline_bytes counts it
    uint8_t*  p = (uint8_t*)mem + ((8 - ((uintptr_t)mem & 7)) & 7);
    XFontLoad L = {0};
    L.f         = f;
    L.inst      = inst;
    L.vary      = vary;
    L.cap       = m.points + 4;
    L.cap_c     = m.contours;
    L.x = (float*)p, p += xfont__al(4 * (size_t)L.cap);
    L.y = (float*)p, p += xfont__al(4 * (size_t)L.cap);
    L.on = p, p += xfont__al(L.cap);
    L.ends = (uint16_t*)p, p += xfont__al(2 * (size_t)L.cap_c);
    XFontPoint* points  = (XFontPoint*)p;
    p                  += xfont__al(sizeof(XFontPoint) * (2 * (size_t)m.points + m.contours));
    uint16_t* ends      = (uint16_t*)p;
    p                  += xfont__al(2 * (size_t)m.contours);
    L.sp                = p;
    L.stack_end         = (uint8_t*)mem + mem_len;

    float pp1x = 0;
    status     = xfont__load(&L, glyph, 0, &pp1x);
    if (status < 0)
        return status;
    for (uint32_t i = 0; pp1x != 0 && i < L.n; i++)
        L.x[i] -= pp1x;

    // Convert to quadratic segments. Contours start at their first on-curve point, or halfway between their last and
    // first points if they have none. Two off-curve points in a row imply an on-curve point halfway between them
    uint32_t np = 0;
    for (uint32_t c = 0; c < L.nc; c++)
    {
        const uint32_t s = c ? L.ends[c - 1] + 1u : 0;
        const uint32_t e = L.ends[c];
        const uint32_t n = e - s + 1;
        uint32_t       k = s;
        while (k <= e && !L.on[k])
            k++;
        float    sx, sy;
        uint32_t from, count;
        if (k <= e)
            sx = L.x[k], sy = L.y[k], from = k - s + 1, count = n - 1;
        else
            sx = (L.x[e] + L.x[s]) * 0.5f, sy = (L.y[e] + L.y[s]) * 0.5f, from = 0, count = n;

        points[np].x = sx, points[np].y = sy, np++;
        float lx = sx, ly = sy, cx = 0, cy = 0;
        int   have_control = 0;
        for (uint32_t j = 0; j <= count; j++)
        {
            // The last point closes the contour back to its start
            float x = sx, y = sy;
            int   on = 1;
            if (j < count)
            {
                const uint32_t i = s + (from + j) % n;
                x = L.x[i], y = L.y[i], on = L.on[i];
            }
            if (on)
            {
                if (!have_control)
                    cx = (lx + x) * 0.5f, cy = (ly + y) * 0.5f;
                points[np].x = cx, points[np].y = cy, np++;
                points[np].x = x, points[np].y = y, np++;
                lx = x, ly = y, have_control = 0;
            }
            else if (have_control)
            {
                const float mx = (cx + x) * 0.5f, my = (cy + y) * 0.5f;
                points[np].x = cx, points[np].y = cy, np++;
                points[np].x = mx, points[np].y = my, np++;
                lx = mx, ly = my, cx = x, cy = y;
            }
            else
                cx = x, cy = y, have_control = 1;
        }
        ends[c] = (uint16_t)(np - 1);
    }
    out->num_points   = (int)np;
    out->num_contours = (int)L.nc;
    out->points       = points;
    out->contour_end  = ends;
    return XFONT_OK;
}

/*~*~*~*~*~*
 ~ Raster ~
 *~*~*~*~*~*/
//
// Signed area accumulation (see the attribution at the top of this file). Curves are flattened into lines first.
// Each edge adds the area it covers in its own cells, and its height to every cell right of it, for every cell row it
// crosses. These go in as differences, one float per cell. A running sum along each row then gives the signed
// coverage, and its absolute value clamped to 1 is the non-zero fill.
//
// Each pixel (subpixel in LCD mode) is XFONT__OVERSAMPLE_X x XFONT__OVERSAMPLE cells, averaged. Accumulation alone is
// exact for a single contour, but adds up where contours overlap. A pixel half covered by two overlapping contours
// comes out fully covered, leaving a dark spot at every join of a crossbar and a stem. Variable fonts keep their
// contours overlapping, so this happens a lot (Inter, Cascadia Code). Smaller cells limit the error to the cells
// where the overlapping edges meet.
//
// Float, not fixed point. The sums carry rounding of around 1e-6 per cell, way below the 1/255 of the output.
//
// The accumulators for a pixel row's XFONT__OVERSAMPLE cell rows are interleaved, so cell (x, j) is at x * os + j.
// That way the running sums of all of them advance together in one vector

#ifndef XFONT__OVERSAMPLE   // Define it before including this file to try another value (1 turns oversampling off)
#define XFONT__OVERSAMPLE 4 // Cell rows per pixel row
#endif
#ifndef XFONT__OVERSAMPLE_X // Cell columns per pixel (subpixel in LCD mode). Accumulation is exact along a row already
#define XFONT__OVERSAMPLE_X 4
#endif

// Quadratics are split until no piece strays more than this from the curve, in pixels (subpixels across in LCD mode)
#define XFONT__FLATNESS (1.0f / 32)

static inline int xfont__raster_box_ok(XFontBitmapBox b)
{
    return b.width >= 0 && b.height >= 0 && b.width <= XFONT_MAX_RASTER_SIZE && b.height <= XFONT_MAX_RASTER_SIZE;
}

XFontBitmapBox xfont_raster_box(const XFontGlyphOutline* ol, float scale, float x_offset, XFontRasterMode mode)
{
    XFontBitmapBox box = {0};
    if (ol->num_points <= 0)
        return box;

    // Control points bound a quadratic, so their box bounds the outline
    float x0 = ol->points[0].x, x1 = x0, y0 = ol->points[0].y, y1 = y0;
    for (int i = 1; i < ol->num_points; i++)
    {
        const XFontPoint p = ol->points[i];
        x0 = p.x < x0 ? p.x : x0, x1 = p.x > x1 ? p.x : x1;
        y0 = p.y < y0 ? p.y : y0, y1 = p.y > y1 ? p.y : y1;
    }
    // The LCD filter spreads each subpixel 1 subpixel either way, so the box reaches 1/3 px further
    // on each side. floor(x - 1/3) is the pixel holding the subpixel left of the first one touched, and ceil(x + 1/3)
    // the end of the pixel holding the one right of the last. A whole extra pixel each side would often be empty
    const int   lcd = (mode & 3) != XFONT_RASTER_GREY;
    const float pad = lcd ? 1.0f / 3 : 0;
    // Edges are rounded to 1/64 px first, like FreeType's 26.6 outlines, so ink reaching less than 1/128 px into a
    // pixel doesn't add a whole row or column (eg. Inter's cap height at 11px is 8.003px). xfont_raster clips that
    // sliver. Clamped so the conversion to int is defined. Boxes that are too big then fail in xfont_raster
    float v[4] = {
        floorf(roundf((x0 * scale + x_offset) * 64) / 64 - pad),
        ceilf(roundf((x1 * scale + x_offset) * 64) / 64 + pad),
        floorf(roundf(y0 * scale * 64) / 64),
        ceilf(roundf(y1 * scale * 64) / 64),
    };
    const int lim = 4 * XFONT_MAX_RASTER_SIZE;
    for (int i = 0; i < 4; i++)
        v[i] = v[i] > -lim ? (v[i] < lim ? v[i] : lim) : -lim; // NaN becomes -lim
    box.left   = (int)v[0];
    box.width  = (int)v[1] - (int)v[0];
    box.top    = (int)v[3];
    box.height = (int)v[3] - (int)v[2];
    return box;
}

size_t xfont_raster_working_memory_size(XFontBitmapBox box, XFontRasterMode mode)
{
    if (!xfont__raster_box_ok(box))
        return 0;
    // One accumulator per cell, plus 2 per row for edges sitting on the right edge. Then a row of coverage per
    // subpixel with 2 zeros each side for the LCD filter, a row of bytes, and 8 for alignment
    const size_t sub   = (size_t)box.width * ((mode & 3) != XFONT_RASTER_GREY ? 3 : 1);
    const size_t cells = (sub * XFONT__OVERSAMPLE_X + 2) * (size_t)box.height * XFONT__OVERSAMPLE;
    return 8 + sizeof(float) * (cells + sub + 4) + sub;
}

XFontStatus xfont_raster(
    const XFontGlyphOutline* ol,
    float                    scale,
    float                    x_offset,
    XFontRasterMode          mode,
    XFontBitmapBox           box,
    uint8_t*                 pixels,
    int                      stride,
    void*                    working_memory,
    size_t                   working_memory_len)
{
    const int lcd      = (mode & 3) != XFONT_RASTER_GREY;
    const int channels = lcd ? 3 : 1; // Subpixels per pixel
    if (!xfont__raster_box_ok(box) || stride < box.width * (lcd ? 4 : 1))
        return XFONT_ERR_RASTER_BOX;
    const size_t need = xfont_raster_working_memory_size(box, mode);
    if (need > working_memory_len)
        return XFONT_ERR_RASTER_WORKING_MEMORY;
    if (box.width == 0 || box.height == 0)
        return XFONT_OK;

    // Raster coordinates are cells: across from the box's left edge, down from its top
    const int   os   = XFONT__OVERSAMPLE;
    const int   osx  = XFONT__OVERSAMPLE_X;
    const int   sw   = box.width * channels; // Subpixels across (pixels in grey mode)
    const int   w    = sw * osx;
    const int   h    = box.height * os;
    const int   rs   = w + 2;
    float*      acc  = (float*)((uint8_t*)working_memory + ((8 - ((uintptr_t)working_memory & 7)) & 7));
    float*      cov  = acc + (size_t)rs * h + 2; // cov[-2] to cov[sw + 1], the ends stay 0
    uint8_t*    sub8 = (uint8_t*)(cov + sw + 2); // LCD: a row of filtered subpixels as bytes
    const float sx   = scale * (float)(channels * osx);
    const float sy   = scale * (float)os;
    const float ox   = (x_offset - (float)box.left) * (float)(channels * osx);
    const float oy   = (float)(box.top * os);
    memset(acc, 0, sizeof(float) * (size_t)rs * h);
    cov[-2] = cov[-1] = cov[sw] = cov[sw + 1] = 0;
#ifdef XFONT__SSE
    // Denormals can really mess up our performance here
    const unsigned csr = _mm_getcsr();
    _mm_setcsr(csr | 0x8040);
#endif

    for (int c = 0; c < ol->num_contours; c++)
    {
        const int s = c ? ol->contour_end[c - 1] + 1 : 0;
        const int e = ol->contour_end[c];
        if (e >= ol->num_points || e < s || ((e - s) & 1))
        {
#ifdef XFONT__SSE
            _mm_setcsr(csr);
#endif
            return XFONT_ERR_BAD_GLYPH;
        }
        for (int k = s; k + 2 <= e; k += 2)
        {
            const XFontPoint* p  = ol->points + k;
            const float       ax = p[0].x * sx + ox, ay = oy - p[0].y * sy;
            const float       bx = p[1].x * sx + ox, by = oy - p[1].y * sy;
            const float       cx = p[2].x * sx + ox, cy = oy - p[2].y * sy;
            const float       ddx = ax - 2 * bx + cx, ddy = ay - 2 * by + cy;

            // A quadratic strays at most |a - 2b + c| / 4 from its chord, and n equal steps of t divide that by n^2.
            // Straight lines (control point halfway) skip the sqrt
            const float nf = (ddx == 0 && ddy == 0)
                                 ? 1
                                 : ceilf(sqrtf(
                                       sqrtf(ddx * ddx / (float)(osx * osx) + ddy * ddy / (float)(os * os)) /
                                       (4 * XFONT__FLATNESS)));
            const int   n  = nf >= 1 ? (nf <= 64 ? (int)nf : 64) : 1; // NaN gives 1
            float       x0 = ax, y0 = ay;
            for (int i = 1; i <= n; i++)
            {
                const float t = (float)i / (float)n, u = 1 - t;
                float       x1 = i == n ? cx : u * u * ax + 2 * u * t * bx + t * t * cx;
                float       y1 = i == n ? cy : u * u * ay + 2 * u * t * by + t * t * cy;

                // The line x0, y0 to x1, y1, per row it crosses inside the box
                {
                    float lx0 = x0, ly0 = y0, lx1 = x1, ly1 = y1, dir = 1;
                    if (ly0 > ly1)
                        lx0 = x1, ly0 = y1, lx1 = x0, ly1 = y0, dir = -1;
                    const float ya = ly0 > 0 ? ly0 : 0, yb = ly1 < (float)h ? ly1 : (float)h;
                    if (ly0 != ly1 && ya < yb)
                    {
                        const float dxdy = (lx1 - lx0) / (ly1 - ly0);
                        const int   r1   = (int)ceilf(yb);
                        float ra = ya, xcur = lx0 + (ya - ly0) * dxdy; // x at the top of this row, stepped per row
                        for (int r = (int)ya; r < r1; r++)
                        {
                            const float rb = (float)(r + 1) < yb ? (float)(r + 1) : yb;
                            const float dh = rb - ra;
                            const float d  = dh * dir; // Signed height in this row
                            float       xa = xcur, xb = xcur + dh * dxdy;
                            xcur = xb, ra = rb;
                            // Clamping x loses nothing. Left of the box, all the height goes to the first pixel.
                            // Right of it, it goes to the accumulators past the last. NaN becomes 0
                            xa = xa > 0 ? (xa < (float)w ? xa : (float)w) : 0;
                            xb = xb > 0 ? (xb < (float)w ? xb : (float)w) : 0;
                            if (xa > xb)
                            {
                                const float tmp = xa;
                                xa = xb, xb = tmp;
                            }
                            // For each pixel column the edge crosses, get its height there and its average x. The
                            // pixel gets the area right of the edge, the next accumulator gets the rest
                            const int ro  = r % os;
                            float*    row = acc + (size_t)(r - ro) * rs + ro; // Cell kx is row[kx * os]
                            const int k0  = (int)xa;
                            if (xb <= (float)(k0 + 1))
                            {
                                const float m       = (xa + xb) * 0.5f - (float)k0;
                                row[k0 * os]       += d * (1 - m);
                                row[(k0 + 1) * os] += d * m;
                            }
                            else
                            {
                                const float per_x = d / (xb - xa);
                                const int   k1    = (int)ceilf(xb);
                                for (int kx = k0; kx < k1; kx++)
                                {
                                    const float xl      = (float)kx > xa ? (float)kx : xa;
                                    const float xr      = (float)(kx + 1) < xb ? (float)(kx + 1) : xb;
                                    const float hk      = per_x * (xr - xl);
                                    const float m       = (xl + xr) * 0.5f - (float)kx;
                                    row[kx * os]       += hk * (1 - m);
                                    row[(kx + 1) * os] += hk * m;
                                }
                            }
                        }
                    }
                }
                x0 = x1, y0 = y1;
            }
        }
    }

    // Running sums to cell coverage, averaged into subpixels. LCD then filters across subpixels with FreeType's light
    // 3 tap filter. Weights sum to 1
    static const float lcd_filter[3] = {85 / 256.0f, 86 / 256.0f, 85 / 256.0f};
    const float        cell_area     = 1.0f / (float)(osx * os);
    for (int r = 0; r < box.height; r++)
    {
        // The pixel row's os cell rows are independent running sums sitting side by side in memory, so the j loops
        // vectorise into one os wide add, abs, min & add per cell column
        {
            const float* a                      = acc + (size_t)r * os * rs;
            float        sum[XFONT__OVERSAMPLE] = {0};
            for (int x = 0; x < sw; x++)
            {
                float c[XFONT__OVERSAMPLE] = {0};
                for (int i = 0; i < XFONT__OVERSAMPLE_X; i++)
                    for (int j = 0; j < XFONT__OVERSAMPLE; j++)
                    {
                        sum[j]        += a[(x * XFONT__OVERSAMPLE_X + i) * XFONT__OVERSAMPLE + j];
                        const float v  = fabsf(sum[j]);
                        c[j]          += v < 1 ? v : 1;
                    }
                float t = 0;
                for (int j = 0; j < XFONT__OVERSAMPLE; j++)
                    t += c[j];
                cov[x] = t;
            }
        }
        uint8_t* out = pixels + (size_t)r * stride;
        if (lcd)
        {
            // Filtered subpixels to bytes, in one pass so it vectorises. The filter reads 1 past each end of the row,
            // which are the zeros around cov
            for (int x = 0; x < sw; x++)
            {
                const float* k = cov + x - 1;
                float        v = lcd_filter[0] * k[0] + lcd_filter[1] * k[1] + lcd_filter[2] * k[2];
                v              = v * cell_area;
                v              = v < 1 ? v : 1;
                sub8[x]        = (uint8_t)(v * 255 + 0.5f);
            }
            // Then pixel x is subpixels 3x to 3x + 2 (R, G, B, or B, G, R on a BGR display), and 0
            const int r_sub = (mode & 3) == XFONT_RASTER_LCD_BGR ? 2 : 0;
            for (int x = 0; x < box.width; x++)
            {
                out[x * 4]     = sub8[x * 3 + r_sub];
                out[x * 4 + 1] = sub8[x * 3 + 1];
                out[x * 4 + 2] = sub8[x * 3 + 2 - r_sub];
                out[x * 4 + 3] = 0;
            }
        }
        else
            for (int x = 0; x < sw; x++)
            {
                float v = cov[x] * cell_area;
                v       = v < 1 ? v : 1;
                out[x]  = (uint8_t)(v * 255 + 0.5f);
            }
    }
#ifdef XFONT__SSE
    _mm_setcsr(csr);
#endif
    return XFONT_OK;
}

/*~*~*~*~*~*~
 ~ Hinting ~
 *~*~*~*~*~*~*/

// The highest (top != 0) or lowest y of the outline's points, in font units. Includes control points like autofit
// does, so the hinted control point lands exactly on the snapped height with the curve inside it
static float xfont__outline_extreme(const XFontGlyphOutline* ol, int top)
{
    float best = ol->points[0].y;
    for (int i = 1; i < ol->num_points; i++)
    {
        const float y = ol->points[i].y;
        best          = (top ? y > best : y < best) ? y : best;
    }
    return best;
}

XFontStatus xfont_hints_init(const XFont* f, const XFontInstance* inst, void* mem, size_t mem_len, XFontHints* h)
{
    // Flat and round reference glyphs, from autofit's Latin blue strings (afblue.dat)
    static const struct
    {
        const char *flat, *round;
        int         top;
    } zone_chars[XFONT_NUM_ZONES] = {
        {"pq", "gj", 0},            // XFONT_ZONE_DESCENDER
        {"HELZxzn", "OCUSoces", 0}, // XFONT_ZONE_BASELINE
        {"xzuv", "oesc", 1},        // XFONT_ZONE_X_HEIGHT
        {"THEZ", "OCQS", 1},        // XFONT_ZONE_CAP_HEIGHT
        {"bdhkl", "", 1},           // XFONT_ZONE_ASCENDER
    };
    enum
    {
        MAX_REFS = 8,
    };
    XFontStatus first_err = XFONT_OK;
    memset(h, 0, sizeof(*h));
    h->max_height = f->units_per_em;
    h->snap_dist  = (float)(f->units_per_em / 40); // Integer division, as autofit
    for (int z = 0; z < XFONT_NUM_ZONES; z++)
    {
        // [0] flat, [1] round. Medians, same as autofit
        float med[2]   = {0, 0};
        int   found[2] = {0, 0};
        for (int kind = 0; kind < 2; kind++)
        {
            const char* chars = kind ? zone_chars[z].round : zone_chars[z].flat;
            float       v[MAX_REFS];
            int         n = 0;
            for (int i = 0; chars[i] && n < MAX_REFS; i++)
            {
                const uint32_t cp    = (uint8_t)chars[i];
                uint16_t       glyph = 0;
                XFontResult    res   = xfont_codepoints_to_glyphs(f, &cp, 1, &glyph, 1);
                if (res.status < 0 || glyph == 0)
                    continue;
                XFontGlyphOutline ol;
                XFontStatus       status = xfont_outline(f, inst, glyph, mem, mem_len, &ol);
                if (status < 0 && first_err == XFONT_OK)
                    first_err = status;
                if (status < 0 || ol.num_points == 0)
                    continue;
                // Insertion sorted
                const float y = xfont__outline_extreme(&ol, zone_chars[z].top);
                int         j = n++;
                for (; j > 0 && v[j - 1] > y; j--)
                    v[j] = v[j - 1];
                v[j] = y;
            }
            found[kind] = n > 0;
            med[kind]   = n > 0 ? v[n / 2] : 0;
        }
        if (!found[0] && !found[1])
            continue;

        XFontZone* zone = &h->zones[z];
        zone->found     = 1;
        zone->ref       = found[0] ? med[0] : med[1];
        zone->shoot     = found[1] ? med[1] : zone->ref;
        // If round glyphs end inside the flat ones, set both to the middle like autofit does
        const int inside = zone_chars[z].top ? zone->shoot < zone->ref : zone->shoot > zone->ref;
        if (inside)
            zone->ref = zone->shoot = (zone->ref + zone->shoot) * 0.5f;
        const float dist = fabsf(zone->shoot);
        h->max_height    = dist > h->max_height ? dist : h->max_height;
    }
    return first_err;
}

// Adds a point to the y mapping where 'c' (scaled pixels) maps to 'f'. Kept sorted by c. If there's already a point
// at c, it's kept
static void xfont__hint_map_add(float* cur, float* fit, int* n, float c, float f)
{
    int i = 0;
    while (i < *n && cur[i] < c)
        i++;
    if (i < *n && cur[i] == c)
        return;
    for (int j = *n; j > i; j--)
        cur[j] = cur[j - 1], fit[j] = fit[j - 1];
    cur[i] = c, fit[i] = f, (*n)++;
}

void xfont_hint(
    const XFontHints*        h,
    float                    scale,
    const XFontGlyphOutline* ol,
    XFontPoint*              points,
    XFontGlyphOutline*       out)
{
    // Rounding decisions are made in 26.6, as autofit makes them, so both go the same way
    float s = scale;
    {
        const XFontZone* xh     = &h->zones[XFONT_ZONE_X_HEIGHT];
        const float      scaled = roundf(xh->shoot * scale * 64);
        const float      fitted = floorf((scaled + 40) / 64) * 64;
        if (xh->found && scaled > 0 && fitted > 0 && fitted != scaled)
        {
            const float fit_scale = scale * fitted / scaled;
            const float change    = h->max_height * (fit_scale - scale);
            if (fabsf(change) < 2)
                s = fit_scale;
        }
    }

    // The zone edges in pixels, scaled by s: [0] ref, [1] shoot
    float zcur[XFONT_NUM_ZONES][2], zfit[XFONT_NUM_ZONES][2];
    for (int z = 0; z < XFONT_NUM_ZONES; z++)
    {
        const XFontZone* zone = &h->zones[z];
        zcur[z][0]            = zone->ref * s;
        zcur[z][1]            = zone->shoot * s;
        zfit[z][0]            = floorf(zcur[z][0] + 0.5f);
        zfit[z][1]            = floorf(zcur[z][1] + 0.5f);
        const float tall      = fabsf(roundf((zone->shoot - zone->ref) * s * 64));
        if (tall <= 48)
        {
            const float over = tall < 32 ? 0 : tall < 48 ? 0.5f : 1;
            zfit[z][1]       = zfit[z][0] + (zone->shoot < zone->ref ? -over : over);
        }
    }

    // The y mapping: sorted by cur, distinct, and fit never decreasing
    float cur[2 * XFONT_NUM_ZONES + 2], fit[2 * XFONT_NUM_ZONES + 2];
    int   n = 0;

    // Snap the glyph's top & bottom to the nearest zone edge on that side within snap_dist (at most 1/2 px), like
    // autofit snaps edges to blue zones. That way round glyphs that overshoot a little more than the zone's reference
    // glyphs (eg. the bottom of a) still sit on the snapped overshoot. Added first so they win over zone edges at the
    // same height
    for (int top = 0; top < 2 && ol->num_points > 0; top++)
    {
        const float e    = xfont__outline_extreme(ol, top) * s;
        float       best = h->snap_dist * s < 0.5f ? h->snap_dist * s : 0.5f, best_fit = 0;
        int         hit = 0;
        for (int z = 0; z < XFONT_NUM_ZONES; z++)
        {
            const int top_zone = z >= XFONT_ZONE_X_HEIGHT; // The enum lists bottom zones first
            for (int k = 0; k < 2 && h->zones[z].found && top_zone == top; k++)
            {
                const float d = fabsf(e - zcur[z][k]);
                if (d < best)
                    best = d, best_fit = zfit[z][k], hit = 1;
            }
        }
        if (hit)
            xfont__hint_map_add(cur, fit, &n, e, best_fit);
    }
    for (int z = 0; z < XFONT_NUM_ZONES; z++)
        for (int k = 0; k < 2 && h->zones[z].found; k++)
            xfont__hint_map_add(cur, fit, &n, zcur[z][k], zfit[z][k]);
    for (int i = 1; i < n; i++)
        fit[i] = fit[i] < fit[i - 1] ? fit[i - 1] : fit[i];

    const float inv = 1 / scale;
    for (int i = 0; i < ol->num_points; i++)
    {
        const float v = ol->points[i].y * s;
        float       y = v;
        if (n > 0 && v <= cur[0])
            y = v + fit[0] - cur[0];
        else if (n > 0 && v >= cur[n - 1])
            y = v + fit[n - 1] - cur[n - 1];
        else if (n > 0)
        {
            int k = 1;
            while (cur[k] < v)
                k++;
            y = fit[k - 1] + (v - cur[k - 1]) * (fit[k] - fit[k - 1]) / (cur[k] - cur[k - 1]);
        }
        points[i].x = ol->points[i].x;
        points[i].y = y * inv;
    }
    out->num_points   = ol->num_points;
    out->num_contours = ol->num_contours;
    out->contour_end  = ol->contour_end;
    out->points       = points;
}

void xfont_get_vmetrics(const XFont* f, int* ascender, int* descender, int* line_gap)
{
    const uint8_t* d = f->data;
    int            a = xfont__s16(d + f->hhea + 4);
    int            s = xfont__s16(d + f->hhea + 6);
    int            g = xfont__s16(d + f->hhea + 8);
    if (f->os2)
    {
        const int use_typo = (xfont__u16(d + f->os2 + 62) & (1 << 7)) != 0;
        if (use_typo || (a == 0 && s == 0))
        {
            a = xfont__s16(d + f->os2 + 68);
            s = xfont__s16(d + f->os2 + 70);
            g = xfont__s16(d + f->os2 + 72);
        }
    }
    *ascender  = a;
    *descender = s;
    *line_gap  = g;
}

const char* xfont_status_string(XFontStatus status)
{
    switch (status)
    {
    case XFONT_OK:
        return "ok";
    case XFONT_WARN_PAGES_FULL:
        return "some cmap pages didn't fit, their lookups use binary search";
    case XFONT_WARN_UNKNOWN_AXIS:
        return "an axis value was for an axis the font doesn't have";
    case XFONT_WARN_AVAR2_IGNORED:
        return "avar version 2 data ignored";
    case XFONT_ERR_OUT_FULL:
        return "output buffer full";
    case XFONT_ERR_TRUNCATED:
        return "file or table truncated";
    case XFONT_ERR_NOT_SFNT:
        return "not a TrueType/OpenType font";
    case XFONT_ERR_CFF:
        return "CFF outlines (OTTO) aren't supported";
    case XFONT_ERR_COLLECTION:
        return "font collections (.ttc) aren't supported";
    case XFONT_ERR_WOFF:
        return "WOFF fonts aren't supported";
    case XFONT_ERR_MISSING_TABLE:
        return "a required table is missing";
    case XFONT_ERR_BAD_TABLE:
        return "a table has invalid values";
    case XFONT_ERR_NO_UNICODE_CMAP:
        return "no Unicode cmap in format 4 or 12";
    case XFONT_ERR_VARIABLE_NO_HVAR:
        return "variable font without HVAR";
    case XFONT_ERR_TOO_MANY_AXES:
        return "too many variation axes";
    case XFONT_ERR_TOO_MANY_REGIONS:
        return "too many HVAR variation regions";
    case XFONT_ERR_VARIABLE_NO_GVAR:
        return "variable font without gvar";
    case XFONT_ERR_OUTLINE_MEM:
        return "maxp says outlines need too much memory";
    case XFONT_ERR_OUTLINE_TOO_BIG:
        return "glyph outline doesn't fit the memory given";
    case XFONT_ERR_BAD_GLYPH:
        return "glyph data is invalid";
    case XFONT_ERR_RASTER_WORKING_MEMORY:
        return "raster working memory smaller than xfont_raster_working_memory_size";
    case XFONT_ERR_RASTER_BOX:
        return "raster box negative, too big or wider than the stride";
    }
    return "unknown status";
}

#endif // XHL_FONT_IMPL
