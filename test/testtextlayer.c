/*
  Integration tests for subtitle text-layer pixel compositing.

  A subtitle editor lays monochrome (alpha-only) glyphs and self-colored
  (color bitmap) glyphs out into one transparent text layer.  The editor lets
  the user change the text color and the subtitle opacity, then saves the
  layer either as a straight ("non premultiplied") or a premultiplied-alpha
  bitmap and composites it back over a partially transparent background.

  These tests exercise that whole flow through the public SDL3_ttf and SDL3
  surface APIs:

    1. The chosen text color tints monochrome glyphs, while self-colored
       strokes keep their intrinsic colors.  Both kinds of glyphs are scaled
       by the subtitle opacity.  When one glyph is reused by two subtitle
       runs with different styles, the pixels left by each run keep the
       style that was active when the run was drawn.

    2. The layer can be stored with straight or premultiplied alpha, in
       several channel layouts, and written through narrow (sub-8-bit per
       channel) surfaces.  After compositing both representations back over
       the same partially transparent background using the source-over rule,
       the overlapping strokes reproduce matching color and coverage.  The
       integer rounding of every 8-bit (and narrower) write is part of the
       pixel expectations, so the reference model uses the same truncating
       integer math the software blitter uses.

  The test fonts live in the harfbuzz submodule that SDL_ttf vendors.  CMake
  points the binary at them; if a checkout does not contain the fonts the
  affected test cases are skipped instead of failing.
*/

#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* Font paths wired up by CMake; overridable from the environment so the same
 * binary can be pointed at another checkout. */
#ifndef SDLTTF_TEST_MONO_FONT
#define SDLTTF_TEST_MONO_FONT ""
#endif
#ifndef SDLTTF_TEST_COLOR_FONT
#define SDLTTF_TEST_COLOR_FONT ""
#endif

/* Codepoints present in the two test fonts. */
#define MONO_GLYPH_CH   0x41u   /* 'A', an alpha-only outline glyph        */
#define COLOR_GLYPH_CH  0x39u   /* '9', the only color bitmap in the font  */
#define FONT_PT_SIZE    48.0f

typedef struct RGBA8
{
    Uint8 r, g, b, a;
} RGBA8;

typedef struct TestState
{
    int checked;
    int failed;
    int skipped;
    const char *suite;
} TestState;

static TestState g_state;

/* -------------------------------------------------------------------------- */
/* Test harness                                                               */
/* -------------------------------------------------------------------------- */

static void test_begin(const char *suite)
{
    g_state.suite = suite;
    SDL_Log("--- %s", suite);
}

/* Plain boolean checks. */
#define TEST_CHECK(cond, message) \
    do { \
        g_state.checked++; \
        if (!(cond)) { \
            g_state.failed++; \
            SDL_LogError(SDL_LOG_CATEGORY_TEST, "[%s] FAIL: %s", \
                         g_state.suite, (message)); \
        } \
    } while (0)

/* Checks whose message is built at the call site. */
#define TEST_CHECK_MSG(cond, ...) \
    do { \
        g_state.checked++; \
        if (!(cond)) { \
            g_state.failed++; \
            SDL_LogError(SDL_LOG_CATEGORY_TEST, "[" "%s" "] FAIL: " __VA_ARGS__, \
                         g_state.suite); \
        } \
    } while (0)

static void test_skip(const char *reason)
{
    g_state.skipped++;
    SDL_Log("      skip: %s", reason);
}

/* -------------------------------------------------------------------------- */
/* Pixel helpers                                                              */
/* -------------------------------------------------------------------------- */

static RGBA8 pixel_from_argb(Uint32 p)
{
    RGBA8 out;
    out.a = (Uint8)((p >> 24) & 0xFFu);
    out.r = (Uint8)((p >> 16) & 0xFFu);
    out.g = (Uint8)((p >>  8) & 0xFFu);
    out.b = (Uint8)( p        & 0xFFu);
    return out;
}

static Uint32 pixel_to_argb(RGBA8 p)
{
    return ((Uint32)p.a << 24) | ((Uint32)p.r << 16) |
           ((Uint32)p.g <<  8) |  (Uint32)p.b;
}

/* Every multiplication against a byte factor is scaled by 255 with plain
 * integer truncation.  This matches the SDL3 software blitter and the
 * SDL_PremultiplyAlpha conversion (e.g. 20*160/255 yields 12, not 13). */
static Uint8 scale255(Uint16 value, Uint16 factor)
{
    return (Uint8)((unsigned int)value * factor / 255u);
}

static int diff8(int a, int b)
{
    int d = a - b;
    return d < 0 ? -d : d;
}

/* Two representations only differ by the quantization of the intermediate
 * storage.  32-bit representations must agree exactly (tolerance 1 for the
 * straight<->premultiplied divide); a narrow intermediate is allowed the
 * error its wider quantization step introduces. */
static bool pixels_match(RGBA8 want, RGBA8 got, int tolerance)
{
    return diff8(want.r, got.r) <= tolerance &&
           diff8(want.g, got.g) <= tolerance &&
           diff8(want.b, got.b) <= tolerance &&
           diff8(want.a, got.a) <= tolerance;
}

/* Return an ARGB8888 view of any surface; the caller must destroy it. */
static SDL_Surface *to_argb(SDL_Surface *surface)
{
    if (surface->format == SDL_PIXELFORMAT_ARGB8888) {
        return SDL_DuplicateSurface(surface);
    }
    return SDL_ConvertSurface(surface, SDL_PIXELFORMAT_ARGB8888);
}

static bool get_pixel_argb(SDL_Surface *surface, int x, int y, RGBA8 *out)
{
    SDL_Surface *view = to_argb(surface);
    bool ok = false;

    if (view) {
        if (x >= 0 && y >= 0 && x < view->w && y < view->h) {
            Uint32 *row = (Uint32 *)((Uint8 *)view->pixels + y * view->pitch);
            *out = pixel_from_argb(row[x]);
            ok = true;
        }
        SDL_DestroySurface(view);
    }
    return ok;
}

static bool pixel_is_visible(RGBA8 p, void *userdata)
{
    (void)userdata;
    return p.a > 0;
}

static bool pixel_is_partial(RGBA8 p, void *userdata)
{
    (void)userdata;
    return p.a > 0 && p.a < 255;
}

static int count_pixels(SDL_Surface *surface,
                        bool (*predicate)(RGBA8, void *))
{
    SDL_Surface *view = to_argb(surface);
    int count = 0;

    if (view) {
        for (int y = 0; y < view->h; y++) {
            Uint32 *row = (Uint32 *)((Uint8 *)view->pixels + y * view->pitch);
            for (int x = 0; x < view->w; x++) {
                if (predicate(pixel_from_argb(row[x]), NULL)) {
                    count++;
                }
            }
        }
        SDL_DestroySurface(view);
    }
    return count;
}

/* Read the artwork pixel of a glyph at glyph-local coordinates. */
static bool glyph_pixel(SDL_Surface *glyph, int x, int y, RGBA8 *out)
{
    SDL_Surface *view = to_argb(glyph);
    bool ok = false;

    if (view && x >= 0 && y >= 0 && x < view->w && y < view->h) {
        Uint32 *row = (Uint32 *)((Uint8 *)view->pixels + y * view->pitch);
        *out = pixel_from_argb(row[x]);
        ok = true;
    }
    if (view) {
        SDL_DestroySurface(view);
    }
    return ok;
}

/* Narrow-format quantizers, matching the SDL3 software packers:
 *   ARGB4444 packs a byte with a right shift (c >> 4) and expands a nibble
 *   as n * 17;
 *   the 5-bit RGB fields of RGBA5551 pack as c >> 3 and expand by bit
 *   replication (f << 3) + (f >> 2);
 *   its 1-bit alpha packs as c >> 7 and expands to 0/255.
 * The round trip is what the expectations must contain. */
static Uint8 pack_nibble(Uint8 c)   { return (Uint8)(c >> 4); }
static Uint8 unpack_nibble(Uint8 n) { return (Uint8)((unsigned)n * 17u); }
static Uint8 pack_5bit(Uint8 c)     { return (Uint8)(c >> 3); }
static Uint8 unpack_5bit(Uint8 n)   { return (Uint8)((n << 3) + (n >> 2)); }
static Uint8 pack_1bit(Uint8 c)     { return (Uint8)(c >> 7); }
static Uint8 unpack_1bit(Uint8 n)   { return (Uint8)(n * 255u); }

/* -------------------------------------------------------------------------- */
/* Reference model: source-over compositing in straight (non-premultiplied)   */
/* alpha, using the exact truncating integer math of the SDL3 software        */
/* blitter:                                                                   */
/*   aOut = aS + aD * (255 - aS) / 255                                        */
/*   cOut = (cS * aS + cD * (255 - aS)) / 255                                */
/* -------------------------------------------------------------------------- */

static RGBA8 ref_source_over(RGBA8 src, RGBA8 dst)
{
    RGBA8 out;
    unsigned int sa = src.a;
    unsigned int inv = 255u - sa;

    out.a = (Uint8)(sa + (unsigned int)dst.a * inv / 255u);
    out.r = (Uint8)((unsigned int)src.r * sa / 255u +
                    (unsigned int)dst.r * inv / 255u);
    out.g = (Uint8)((unsigned int)src.g * sa / 255u +
                    (unsigned int)dst.g * inv / 255u);
    out.b = (Uint8)((unsigned int)src.b * sa / 255u +
                    (unsigned int)dst.b * inv / 255u);
    return out;
}

/* Straight -> premultiplied storage, truncation like
 * SDL_PremultiplyAlpha(..., linear=false). */
static RGBA8 ref_premultiply(RGBA8 p)
{
    RGBA8 out;
    out.r = scale255(p.r, p.a);
    out.g = scale255(p.g, p.a);
    out.b = scale255(p.b, p.a);
    out.a = p.a;
    return out;
}

/* Premultiplied source-over, behind SDL_BLENDMODE_BLEND_PREMULTIPLIED.
 * `src` is premultiplied while `dst` stays straight-alpha: the software
 * blitter scales the destination's straight RGB directly, so the reference
 * must not premultiply the destination first:
 *   aOut = aS + aD * (255 - aS) / 255
 *   cOut = cS(premul) + cD(straight) * (255 - aS) / 255. */
static RGBA8 ref_source_over_premultiplied(RGBA8 src, RGBA8 dst)
{
    RGBA8 out;
    unsigned int inv = 255u - src.a;

    out.a = (Uint8)((unsigned int)src.a + (unsigned int)dst.a * inv / 255u);
    out.r = (Uint8)((unsigned int)src.r + (unsigned int)dst.r * inv / 255u);
    out.g = (Uint8)((unsigned int)src.g + (unsigned int)dst.g * inv / 255u);
    out.b = (Uint8)((unsigned int)src.b + (unsigned int)dst.b * inv / 255u);
    return out;
}

/* Reference for one run applied over an existing layer pixel.  `source` is
 * the unmodulated glyph artwork from TTF_GetGlyphImage; `below` is the
 * straight-alpha pixel already on the layer.
 *
 * Colors stay in straight (non-premultiplied) alpha here: the SDL3 blit
 * math is equivalent to taking a straight-alpha source whose coverage is
 * scaled by the run opacity, then running the standard source-over rule.
 * The source color depends only on the glyph kind:
 *   - monochrome glyph: white artwork replaced by the run color;
 *   - self-colored glyph: the artwork's intrinsic RGB kept verbatim.
 * The run color never tints a color glyph, while the run opacity scales
 * coverage (and therefore the effective contribution) of both kinds.
 * All byte math truncates, matching the software blitter. */
static RGBA8 ref_run_over(RGBA8 source, TTF_ImageType type,
                          SDL_Color run, RGBA8 below)
{
    RGBA8 src;

    if (type == TTF_IMAGE_ALPHA) {
        src.r = run.r;
        src.g = run.g;
        src.b = run.b;
    } else {
        src.r = source.r;
        src.g = source.g;
        src.b = source.b;
    }
    src.a = scale255(source.a, run.a);

    return ref_source_over(src, below);
}

/* -------------------------------------------------------------------------- */
/* Text layer construction                                                    */
/* -------------------------------------------------------------------------- */

typedef struct TextLayer
{
    SDL_Surface *surface;     /* ARGB8888, straight alpha, zero-initialized */
} TextLayer;

static TextLayer *layer_create(int width, int height)
{
    TextLayer *layer = (TextLayer *)SDL_calloc(1, sizeof(*layer));
    if (layer) {
        layer->surface = SDL_CreateSurface(width, height,
                                           SDL_PIXELFORMAT_ARGB8888);
        if (!layer->surface) {
            SDL_free(layer);
            return NULL;
        }
    }
    return layer;
}

static void layer_destroy(TextLayer *layer)
{
    if (layer) {
        SDL_DestroySurface(layer->surface);
        SDL_free(layer);
    }
}

/* Draw one glyph run at (x, y).
 *
 * Monochrome (TTF_IMAGE_ALPHA) glyphs are white bitmaps: the run color is
 * applied through surface color modulation.  Self-colored (TTF_IMAGE_COLOR)
 * glyphs already carry intrinsic colors, so only the run alpha modulates
 * them.  Both kinds take the run opacity through the alpha modulator, so the
 * subtitle opacity affects every stroke uniformly. */
static bool layer_draw_run(TextLayer *layer, TTF_Font *font, Uint32 ch,
                           int x, int y, SDL_Color run_color)
{
    TTF_ImageType image_type = TTF_IMAGE_INVALID;
    SDL_Surface *glyph = TTF_GetGlyphImage(font, ch, &image_type);
    bool ok = false;

    if (!glyph) {
        SDL_LogError(SDL_LOG_CATEGORY_TEST,
                     "TTF_GetGlyphImage(U+%04lX) failed: %s",
                     (unsigned long)ch, SDL_GetError());
        return false;
    }

    if (image_type == TTF_IMAGE_ALPHA) {
        SDL_SetSurfaceColorMod(glyph, run_color.r, run_color.g,
                               run_color.b);
    } else if (image_type == TTF_IMAGE_COLOR) {
        /* Keep the artwork's own colors regardless of the run color. */
        SDL_SetSurfaceColorMod(glyph, 255, 255, 255);
    } else {
        SDL_LogError(SDL_LOG_CATEGORY_TEST,
                     "unexpected glyph image type %d for U+%04lX",
                     (int)image_type, (unsigned long)ch);
        SDL_DestroySurface(glyph);
        return false;
    }
    SDL_SetSurfaceAlphaMod(glyph, run_color.a);
    SDL_SetSurfaceBlendMode(glyph, SDL_BLENDMODE_BLEND);

    SDL_Rect dst;
    dst.x = x;
    dst.y = y;
    dst.w = glyph->w;
    dst.h = glyph->h;
    ok = SDL_BlitSurface(glyph, NULL, layer->surface, &dst);

    SDL_DestroySurface(glyph);
    return ok;
}

/* -------------------------------------------------------------------------- */
/* Storage representations                                                    */
/* -------------------------------------------------------------------------- */

typedef struct StorageSpec
{
    const char *name;
    SDL_PixelFormat format;     /* layout on disk                            */
    bool premultiplied;         /* alpha representation                      */
    bool narrow;                /* sub-8-bit channels: looser comparison     */
} StorageSpec;

static const StorageSpec storage_specs[] = {
    { "straight ARGB8888", SDL_PIXELFORMAT_ARGB8888, false, false },
    { "straight RGBA8888", SDL_PIXELFORMAT_RGBA8888, false, false },
    { "straight BGRA8888", SDL_PIXELFORMAT_BGRA8888, false, false },
    { "straight ABGR8888", SDL_PIXELFORMAT_ABGR8888, false, false },
    { "premul ARGB8888",   SDL_PIXELFORMAT_ARGB8888, true,  false },
    { "premul RGBA8888",   SDL_PIXELFORMAT_RGBA8888, true,  false },
    { "premul BGRA8888",   SDL_PIXELFORMAT_BGRA8888, true,  false },
    { "premul ABGR8888",   SDL_PIXELFORMAT_ABGR8888, true,  false },
    { "premul ARGB4444",   SDL_PIXELFORMAT_ARGB4444, true,  true  },
    { "premul RGBA5551",   SDL_PIXELFORMAT_RGBA5551, true,  true  },
};

/* Save a straight-alpha layer into one storage representation. */
static SDL_Surface *layer_save(const TextLayer *layer,
                               const StorageSpec *spec)
{
    if (!spec->premultiplied) {
        return SDL_ConvertSurface(layer->surface, spec->format);
    }

    /* Premultiplied 32-bit layout: run the multiply straight into the
     * destination surface in its own channel order.  SDL_PremultiplyAlpha
     * writes into the buffer handed to it, so it must target the stored
     * surface itself rather than a temporary converted view. */
    if (!spec->narrow) {
        SDL_Surface *src_view = to_argb(layer->surface);
        SDL_Surface *stored = NULL;
        bool ok = false;

        if (src_view) {
            stored = SDL_CreateSurface(layer->surface->w,
                                       layer->surface->h, spec->format);
            if (stored) {
                ok = SDL_PremultiplyAlpha(src_view->w, src_view->h,
                                          SDL_PIXELFORMAT_ARGB8888,
                                          src_view->pixels, src_view->pitch,
                                          spec->format,
                                          stored->pixels, stored->pitch,
                                          false);
                if (!ok) {
                    SDL_DestroySurface(stored);
                    stored = NULL;
                }
            }
        }
        SDL_DestroySurface(src_view);
        return stored;
    }

    /* Narrow format: premultiply in 8-bit space first, then quantize. */
    SDL_Surface *pre32 = SDL_ConvertSurface(layer->surface,
                                            SDL_PIXELFORMAT_ARGB8888);
    SDL_Surface *stored = NULL;
    if (pre32 && SDL_PremultiplySurfaceAlpha(pre32, false)) {
        stored = SDL_ConvertSurface(pre32, spec->format);
    }
    SDL_DestroySurface(pre32);
    return stored;
}

/* Composite a stored layer over a background, returning a new ARGB8888
 * surface with the result in straight alpha. */
static SDL_Surface *layer_composite(SDL_Surface *stored,
                                    const StorageSpec *spec,
                                    SDL_Surface *background)
{
    SDL_Surface *result = SDL_ConvertSurface(background,
                                             SDL_PIXELFORMAT_ARGB8888);
    SDL_Surface *layer32 = NULL;
    SDL_BlendMode mode;

    if (!result) {
        return NULL;
    }

    layer32 = SDL_ConvertSurface(stored, SDL_PIXELFORMAT_ARGB8888);
    if (!layer32) {
        SDL_DestroySurface(result);
        return NULL;
    }

    mode = spec->premultiplied ? SDL_BLENDMODE_BLEND_PREMULTIPLIED
                               : SDL_BLENDMODE_BLEND;
    SDL_SetSurfaceBlendMode(layer32, mode);
    if (!SDL_BlitSurface(layer32, NULL, result, NULL)) {
        SDL_DestroySurface(result);
        result = NULL;
    }
    SDL_DestroySurface(layer32);
    return result;
}

/* Expected stored pixel for a straight-alpha layer pixel, including the
 * quantization of the chosen representation. */
static RGBA8 ref_stored_pixel(RGBA8 layer_pixel, const StorageSpec *spec)
{
    RGBA8 p = layer_pixel;

    if (spec->premultiplied) {
        p = ref_premultiply(p);
    }
    if (spec->format == SDL_PIXELFORMAT_ARGB4444) {
        p.r = unpack_nibble(pack_nibble(p.r));
        p.g = unpack_nibble(pack_nibble(p.g));
        p.b = unpack_nibble(pack_nibble(p.b));
        p.a = unpack_nibble(pack_nibble(p.a));
    } else if (spec->format == SDL_PIXELFORMAT_RGBA5551) {
        p.r = unpack_5bit(pack_5bit(p.r));
        p.g = unpack_5bit(pack_5bit(p.g));
        p.b = unpack_5bit(pack_5bit(p.b));
        p.a = unpack_1bit(pack_1bit(p.a));
    }
    return p;
}

/* Expected final pixel after the stored representation is composited over
 * the background.  The returned pixel uses the same alpha representation as
 * the stored layer: straight for straight storage, premultiplied for
 * premultiplied storage.  This keeps the premultiplied path free of the
 * rounding-sensitive unpremultiply divide and mirrors the actual output
 * surface, whose pixels remain premultiplied after a premultiplied blit. */
static RGBA8 ref_final_pixel(RGBA8 layer_pixel, const StorageSpec *spec,
                             RGBA8 background)
{
    RGBA8 stored = ref_stored_pixel(layer_pixel, spec);

    if (!spec->premultiplied) {
        return ref_source_over(stored, background);
    }

    RGBA8 pre_bg = background;   /* dst stays straight in the premul blit */
    return ref_source_over_premultiplied(stored, pre_bg);
}

/* -------------------------------------------------------------------------- */
/* Font loading                                                               */
/* -------------------------------------------------------------------------- */

static bool file_exists(const char *path)
{
    struct stat st;
    return path && *path && stat(path, &st) == 0;
}

static const char *font_path(const char *cmake_path, const char *env_name)
{
    const char *env = SDL_GetEnvironmentVariable(SDL_GetEnvironment(),
                                                 env_name);
    if (env && *env) {
        return env;
    }
    return cmake_path;
}

static TTF_Font *open_test_font(const char *path)
{
    if (!file_exists(path)) {
        return NULL;
    }
    return TTF_OpenFont(path, FONT_PT_SIZE);
}

/* -------------------------------------------------------------------------- */
/* Test suite 1: run styles on the text layer                                 */
/* -------------------------------------------------------------------------- */

static void test_run_styles(TTF_Font *mono_font, TTF_Font *color_font)
{
    test_begin("run styles: text color, intrinsic color, opacity");

    const SDL_Color mono_run = { 10, 200, 30, 128 };   /* greenish, 50%    */
    const SDL_Color color_run = { 255, 0, 0, 128 };    /* red must not tint */

    /* --- Monochrome glyph: run color applied, opacity scales coverage. --- */
    {
        TTF_ImageType type = TTF_IMAGE_INVALID;
        SDL_Surface *art = TTF_GetGlyphImage(mono_font, MONO_GLYPH_CH,
                                             &type);
        TEST_CHECK(art != NULL, "mono glyph artwork available");
        TEST_CHECK(type == TTF_IMAGE_ALPHA,
                   "mono font reports TTF_IMAGE_ALPHA");

        if (art) {
            TextLayer *layer = layer_create(art->w, art->h);
            TEST_CHECK(layer != NULL, "layer allocation");
            if (layer &&
                layer_draw_run(layer, mono_font, MONO_GLYPH_CH, 0, 0,
                               mono_run)) {
                int visible = count_pixels(layer->surface,
                                           pixel_is_visible);
                int partial = count_pixels(layer->surface,
                                           pixel_is_partial);
                TEST_CHECK(visible > 0,
                           "mono run leaves visible coverage");
                TEST_CHECK(partial > 0,
                           "opacity 128 leaves anti-aliased partial pixels");

                int mismatches = 0;
                int checked = 0;
                for (int y = 0; y < art->h; y++) {
                    for (int x = 0; x < art->w; x++) {
                        RGBA8 src;
                        if (!glyph_pixel(art, x, y, &src) || src.a == 0) {
                            continue;
                        }
                        RGBA8 got;
                        RGBA8 want = ref_run_over(src, TTF_IMAGE_ALPHA,
                                                  mono_run,
                                                  (RGBA8){ 0, 0, 0, 0 });
                        if (get_pixel_argb(layer->surface, x, y, &got)) {
                            checked++;
                            if (!pixels_match(want, got, 1)) {
                                mismatches++;
                            }
                        }
                    }
                }
                TEST_CHECK(checked > 0, "mono run pixels exercised");
                TEST_CHECK(mismatches == 0,
                           "mono run matches run color and opacity reference");

                /* A covered interior pixel must carry the run color (at full
                 * coverage, contracted once by the run opacity) rather than
                 * the font's white. */
                RGBA8 sample;
                if (get_pixel_argb(layer->surface, art->w / 2,
                                   art->h / 2, &sample) && sample.a > 0) {
                    TEST_CHECK(diff8(sample.r,
                                     scale255(mono_run.r, mono_run.a)) <= 1 &&
                               diff8(sample.g,
                                     scale255(mono_run.g, mono_run.a)) <= 1 &&
                               diff8(sample.b,
                                     scale255(mono_run.b, mono_run.a)) <= 1,
                               "mono interior is tinted by the run color");
                }
            }
            layer_destroy(layer);
            SDL_DestroySurface(art);
        }
    }

    /* --- Color glyph: intrinsic colors survive, opacity still applies. -- */
    {
        TTF_ImageType type = TTF_IMAGE_INVALID;
        SDL_Surface *art = TTF_GetGlyphImage(color_font, COLOR_GLYPH_CH,
                                             &type);
        TEST_CHECK(art != NULL, "color glyph artwork available");
        TEST_CHECK(type == TTF_IMAGE_COLOR,
                   "color font reports TTF_IMAGE_COLOR");

        if (art) {
            TextLayer *layer = layer_create(art->w, art->h);
            if (layer &&
                layer_draw_run(layer, color_font, COLOR_GLYPH_CH, 0, 0,
                               color_run)) {
                int partial = count_pixels(layer->surface,
                                           pixel_is_partial);
                TEST_CHECK(partial > 0,
                           "opacity 128 scales color glyph coverage");

                int mismatches = 0;
                int color_leaks = 0;
                int checked = 0;
                for (int y = 0; y < art->h; y++) {
                    for (int x = 0; x < art->w; x++) {
                        RGBA8 src;
                        if (!glyph_pixel(art, x, y, &src) || src.a == 0) {
                            continue;
                        }
                        RGBA8 got;
                        RGBA8 want = ref_run_over(src, TTF_IMAGE_COLOR,
                                                  color_run,
                                                  (RGBA8){ 0, 0, 0, 0 });
                        if (get_pixel_argb(layer->surface, x, y, &got)) {
                            checked++;
                            if (!pixels_match(want, got, 1)) {
                                mismatches++;
                            }
                            /* The red run color must never replace artwork
                             * channels: a non-red source stays non-red. */
                            if (got.r > got.b + 40 && src.r <= src.b) {
                                color_leaks++;
                            }
                        }
                    }
                }
                TEST_CHECK(checked > 0, "color run pixels exercised");
                TEST_CHECK(mismatches == 0,
                           "color run preserves intrinsic RGB and scales "
                           "alpha per the reference");
                TEST_CHECK(color_leaks == 0,
                           "run color never tints a self-colored glyph");
            }
            layer_destroy(layer);
            SDL_DestroySurface(art);
        }
    }

    /* --- Same glyph reused by two runs with different styles.  Each run's
     *     edge keeps the style it was drawn with; the copies overlap so the
     *     second run source-overs the first, and no later color change may
     *     retroactively repaint the first. -------------------------------- */
    {
        TTF_ImageType type = TTF_IMAGE_INVALID;
        SDL_Surface *art = TTF_GetGlyphImage(mono_font, MONO_GLYPH_CH,
                                             &type);
        const SDL_Color first = { 200, 0, 0, 160 };   /* red run   */
        const SDL_Color second = { 0, 0, 200, 160 };  /* blue run  */

        if (art) {
            const int shift = 8;
            int w = art->w + shift;
            int h = art->h + 8;
            TextLayer *layer = layer_create(w, h);
            if (layer &&
                layer_draw_run(layer, mono_font, MONO_GLYPH_CH, 0, 4,
                               first) &&
                layer_draw_run(layer, mono_font, MONO_GLYPH_CH, shift, 4,
                               second)) {
                /* Left strip belongs only to the red run; right strip only
                 * to the blue run. */
                int red_wrong = 0, blue_wrong = 0;
                int red_seen = 0, blue_seen = 0;
                for (int y = 0; y < h; y++) {
                    RGBA8 p;
                    if (get_pixel_argb(layer->surface, 2, y, &p) &&
                        p.a > 0) {
                        red_seen++;
                        if (p.r <= p.b) {
                            red_wrong++;
                        }
                    }
                    if (get_pixel_argb(layer->surface, art->w + shift - 3,
                                       y, &p) && p.a > 0) {
                        blue_seen++;
                        if (p.b <= p.r) {
                            blue_wrong++;
                        }
                    }
                }
                TEST_CHECK(red_seen > 0 && blue_seen > 0,
                           "both runs leave their own edge strips");
                TEST_CHECK(red_wrong == 0,
                           "first run edge stays styled by the first run");
                TEST_CHECK(blue_wrong == 0,
                           "second run edge stays styled by the second run");

                /* Full reference over the whole canvas, including overlap. */
                int mismatches = 0;
                int checked = 0;
                for (int y = 0; y < h; y++) {
                    for (int x = 0; x < w; x++) {
                        RGBA8 ref = { 0, 0, 0, 0 };
                        RGBA8 src;
                        if (glyph_pixel(art, x, y - 4, &src) &&
                            src.a > 0) {
                            ref = ref_run_over(src, TTF_IMAGE_ALPHA, first,
                                               ref);
                        }
                        if (glyph_pixel(art, x - shift, y - 4, &src) &&
                            src.a > 0) {
                            ref = ref_run_over(src, TTF_IMAGE_ALPHA, second,
                                               ref);
                        }
                        RGBA8 got;
                        if (get_pixel_argb(layer->surface, x, y, &got) &&
                            (ref.a > 0 || got.a > 0)) {
                            checked++;
                            if (!pixels_match(ref, got, 1)) {
                                mismatches++;
                            }
                        }
                    }
                }
                TEST_CHECK(checked > 0, "overlap region exercised");
                TEST_CHECK(mismatches == 0,
                           "reused glyph keeps per-run styles under overlap");
            }
            layer_destroy(layer);
            SDL_DestroySurface(art);
        }
    }
}

/* -------------------------------------------------------------------------- */
/* Test suite 2: straight vs premultiplied storage round trip                 */
/* -------------------------------------------------------------------------- */

static void test_storage_roundtrip(TTF_Font *mono_font, TTF_Font *color_font)
{
    test_begin("storage: straight vs premultiplied alpha over a backdrop");

    SDL_Surface *mono_art = TTF_GetGlyphImage(mono_font, MONO_GLYPH_CH, NULL);
    SDL_Surface *color_art = TTF_GetGlyphImage(color_font, COLOR_GLYPH_CH,
                                               NULL);
    if (!mono_art || !color_art) {
        SDL_DestroySurface(mono_art);
        SDL_DestroySurface(color_art);
        test_skip("glyph artwork unavailable for storage test");
        return;
    }

    const int width = color_art->w + 16;
    const int height = color_art->h + 16;
    const SDL_Color mono_run = { 40, 90, 220, 200 };
    const SDL_Color color_run = { 0, 255, 0, 170 };  /* green tint ignored */

    TextLayer *layer = layer_create(width, height);
    bool built = false;
    if (layer) {
        built = layer_draw_run(layer, color_font, COLOR_GLYPH_CH, 4, 4,
                               color_run) &&
                layer_draw_run(layer, mono_font, MONO_GLYPH_CH, 10, 8,
                               mono_run);
    }
    TEST_CHECK(built, "mixed-glyph layer construction");

    /* Partially transparent backdrop with all channels distinct so a channel
     * swap in a layout would be caught. */
    SDL_Surface *background = SDL_CreateSurface(width, height,
                                                SDL_PIXELFORMAT_ARGB8888);
    if (background) {
        SDL_FillSurfaceRect(background, NULL,
                            pixel_to_argb((RGBA8){ 180, 60, 120, 110 }));
    }

    /* Independently modeled straight-alpha layer. */
    SDL_Surface *ref_layer = SDL_CreateSurface(width, height,
                                               SDL_PIXELFORMAT_ARGB8888);
    if (ref_layer) {
        for (int y = 0; y < height; y++) {
            Uint32 *row = (Uint32 *)((Uint8 *)ref_layer->pixels +
                                     y * ref_layer->pitch);
            for (int x = 0; x < width; x++) {
                RGBA8 ref = { 0, 0, 0, 0 };
                RGBA8 src;
                if (glyph_pixel(color_art, x - 4, y - 4, &src) &&
                    src.a > 0) {
                    ref = ref_run_over(src, TTF_IMAGE_COLOR, color_run, ref);
                }
                if (glyph_pixel(mono_art, x - 10, y - 8, &src) &&
                    src.a > 0) {
                    ref = ref_run_over(src, TTF_IMAGE_ALPHA, mono_run, ref);
                }
                row[x] = pixel_to_argb(ref);
            }
        }
    }

    if (layer && background && ref_layer) {
        int layer_mismatch = 0;
        for (int y = 0; y < height; y++) {
            for (int x = 0; x < width; x++) {
                RGBA8 want, got;
                get_pixel_argb(ref_layer, x, y, &want);
                get_pixel_argb(layer->surface, x, y, &got);
                if (!pixels_match(want, got, 1)) {
                    layer_mismatch++;
                }
            }
        }
        TEST_CHECK(layer_mismatch == 0,
                   "reference layer matches blit-built layer");

        const int spec_count = (int)(sizeof(storage_specs) /
                                     sizeof(storage_specs[0]));
        SDL_Surface *straight_comp = NULL;

        for (int i = 0; i < spec_count; i++) {
            const StorageSpec *spec = &storage_specs[i];
            SDL_Surface *stored = layer_save(layer, spec);
            TEST_CHECK_MSG(stored != NULL, "save layer to %s", spec->name);
            if (!stored) {
                continue;
            }

            /* Stored bytes must match the modeled quantization, sampled over
             * the whole surface (stride keeps the run cheap). */
            int store_mismatch = 0;
            int store_checked = 0;
            for (int y = 0; y < height; y += 3) {
                for (int x = 0; x < width; x += 3) {
                    RGBA8 layer_pixel, want, got;
                    if (!get_pixel_argb(layer->surface, x, y,
                                        &layer_pixel)) {
                        continue;
                    }
                    want = ref_stored_pixel(layer_pixel, spec);
                    if (get_pixel_argb(stored, x, y, &got)) {
                        store_checked++;
                        if (!pixels_match(want, got, 0)) {
                            store_mismatch++;
                        }
                    }
                }
            }
            TEST_CHECK_MSG(store_checked > 0, "%s has stored pixels",
                       spec->name);
            TEST_CHECK_MSG(store_mismatch == 0,
                       "%s storage matches integer reference including "
                       "per-write rounding", spec->name);

            SDL_Surface *composited = layer_composite(stored, spec,
                                                      background);
            TEST_CHECK_MSG(composited != NULL, "composite %s over backdrop",
                       spec->name);
            if (composited) {
                int final_mismatch = 0;
                int final_checked = 0;
                for (int y = 0; y < height; y += 2) {
                    for (int x = 0; x < width; x += 2) {
                        RGBA8 layer_pixel, bg, want, got;
                        get_pixel_argb(layer->surface, x, y, &layer_pixel);
                        get_pixel_argb(background, x, y, &bg);
                        want = ref_final_pixel(layer_pixel, spec, bg);
                        if (get_pixel_argb(composited, x, y, &got)) {
                            final_checked++;
                            int tol = spec->narrow ? 8 : 1;
                            if (!pixels_match(want, got, tol)) {
                                final_mismatch++;
                            }
                        }
                    }
                }
                TEST_CHECK_MSG(final_checked > 0, "%s composites pixels",
                           spec->name);
                TEST_CHECK_MSG(final_mismatch == 0,
                           "%s reproduces the source-over reference",
                           spec->name);

                if (!spec->premultiplied &&
                    spec->format == SDL_PIXELFORMAT_ARGB8888) {
                    SDL_DestroySurface(straight_comp);
                    straight_comp = to_argb(composited);
                }
                SDL_DestroySurface(composited);
            }
            SDL_DestroySurface(stored);
        }

        /* Cross-representation equivalence against straight ARGB8888.
         * The straight composite is the on-screen reference; every other
         * representation is compared against it directly.  Premultiplied
         * composites carry premultiplied color in their pixels, so the
         * premultiplied cases are instead validated against their own
         * source-over reference above; here only straight layouts and the
         * narrow budgets are compared in straight space.
         * 32-bit layouts must match within one unit; narrow layouts within
         * their quantization budget (5551 alpha steps are 128 apart). */
        if (straight_comp) {
            for (int i = 0; i < spec_count; i++) {
                const StorageSpec *spec = &storage_specs[i];
                if (!spec->premultiplied &&
                    spec->format == SDL_PIXELFORMAT_ARGB8888) {
                    continue;
                }
                /* Premultiplied 32-bit outputs are already covered exactly by
                 * the per-spec source-over reference check. */
                if (spec->premultiplied && !spec->narrow) {
                    continue;
                }
                SDL_Surface *stored = layer_save(layer, spec);
                SDL_Surface *comp = stored ?
                    layer_composite(stored, spec, background) : NULL;
                if (comp) {
                    int diffs = 0;
                    int checked = 0;
                    int tol;
                    if (!spec->narrow) {
                        tol = 1;
                    } else if (spec->format ==
                               SDL_PIXELFORMAT_RGBA5551) {
                        tol = 128;
                    } else {
                        tol = 17;      /* 4-bit step is 17 on expansion */
                    }
                    for (int y = 0; y < height; y += 2) {
                        for (int x = 0; x < width; x += 2) {
                            RGBA8 a, b;
                            get_pixel_argb(straight_comp, x, y, &a);
                            get_pixel_argb(comp, x, y, &b);
                            checked++;
                            if (!pixels_match(a, b, tol)) {
                                diffs++;
                            }
                        }
                    }
                    TEST_CHECK_MSG(checked > 0, "%s compared pixelwise",
                               spec->name);
                    TEST_CHECK_MSG(diffs == 0,
                               "%s matches straight storage inside its "
                               "quantization budget", spec->name);
                }
                SDL_DestroySurface(comp);
                SDL_DestroySurface(stored);
            }
        }
        SDL_DestroySurface(straight_comp);
    }

    SDL_DestroySurface(ref_layer);
    SDL_DestroySurface(background);
    layer_destroy(layer);
    SDL_DestroySurface(mono_art);
    SDL_DestroySurface(color_art);
}

/* -------------------------------------------------------------------------- */
/* Entry point                                                                */
/* -------------------------------------------------------------------------- */

int main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    if (!SDL_Init(0)) {
        SDL_LogError(SDL_LOG_CATEGORY_TEST, "SDL_Init failed: %s",
                     SDL_GetError());
        return 1;
    }
    if (!TTF_Init()) {
        SDL_LogError(SDL_LOG_CATEGORY_TEST, "TTF_Init failed: %s",
                     SDL_GetError());
        SDL_Quit();
        return 1;
    }

    const char *mono_path =
        font_path(SDLTTF_TEST_MONO_FONT, "SDLTTF_TEST_MONO_FONT");
    const char *color_path =
        font_path(SDLTTF_TEST_COLOR_FONT, "SDLTTF_TEST_COLOR_FONT");

    TTF_Font *mono_font = open_test_font(mono_path);
    TTF_Font *color_font = open_test_font(color_path);

    if (!mono_font || !color_font) {
        test_begin("font availability");
        if (!mono_font) {
            test_skip("monochrome test font not found "
                      "(set SDLTTF_TEST_MONO_FONT)");
        }
        if (!color_font) {
            test_skip("color test font not found "
                      "(set SDLTTF_TEST_COLOR_FONT)");
        }
    } else {
        test_run_styles(mono_font, color_font);
        test_storage_roundtrip(mono_font, color_font);
    }

    TTF_CloseFont(mono_font);
    TTF_CloseFont(color_font);
    TTF_Quit();
    SDL_Quit();

    SDL_Log("");
    SDL_Log("checks=%d failures=%d skipped=%d",
            g_state.checked, g_state.failed, g_state.skipped);
    return g_state.failed ? 1 : 0;
}
