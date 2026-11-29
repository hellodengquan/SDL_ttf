/*
  Integration tests for hard line breaks in laid out and rasterized text.

  Subtitle cards receive multi-line text pasted from many different editors.
  The layout contract under test is:

    - a carriage return ("\r"), a line feed ("\n") and a pair CR LF ("\r\n")
      each represent exactly one hard line break;
    - a hard break that was intentionally left in the source, and in
      particular a blank line, is preserved: the empty line occupies a full
      line of the image;
    - when a manual break lands on the wrap width limit, the image height and
      the ink placement of every line agree with the source text range that
      the line represents.

  The test drives the public TTF_Text API with the surface text engine: it
  lays the text out, queries the source range of each line, rasterizes the
  whole card to an RGBA surface, and compares the ink of each line with a
  stand-alone rendering of the source bytes belonging to that line.  An
  empty source line must produce an empty band of the image.

  This test is standalone: it takes the path of a font file as its only
  argument and exits with a non-zero status if any check fails.
*/

#include <limits.h>

#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>

static TTF_Font *font;
static TTF_TextEngine *engine;
static int checks;
static int failures;

#define CHECK(condition, ...)                   \
    do {                                        \
        ++checks;                               \
        if (!(condition)) {                     \
            ++failures;                         \
            SDL_Log("FAIL %s:%d: ", __FILE__, __LINE__); \
            SDL_Log(__VA_ARGS__);               \
        }                                       \
    } while (0)

#define MAX_SEGMENTS 16

/* One line of the source text, split on hard breaks. `text` is the visible
 * content of the line (without its break); `offset` is the byte offset
 * where the line starts in the source; `break_len` is 0, 1 or 2 and is the
 * length of the break that terminates the line, or 0 for the final line. */
typedef struct Segment
{
    const char *text;
    int text_len;
    int offset;
    int break_len;
} Segment;

typedef struct InkBounds
{
    int x0, y0;     /* first inked column/row, inclusive */
    int x1, y1;     /* last inked column/row, exclusive */
} InkBounds;

static bool InkBoundsEmpty(InkBounds bounds)
{
    return bounds.x1 <= bounds.x0 || bounds.y1 <= bounds.y0;
}

/* Split the source text into lines on hard breaks. A CR LF pair is a single
 * break; a lone CR and a lone LF are breaks as well. Consecutive breaks
 * produce empty segments, which are the blank lines the card must keep. */
static int SplitLines(const char *src, Segment *segments, int max_segments, char *storage)
{
    const char *p = src;
    int num = 0;
    char *out = storage;

    while (*p && num < max_segments) {
        Segment *seg = &segments[num];
        seg->offset = (int)(p - src);
        seg->text = out;
        while (*p && *p != '\r' && *p != '\n') {
            *out++ = *p++;
        }
        seg->text_len = (int)(out - seg->text);
        *out++ = '\0';
        seg->break_len = 0;
        if (*p == '\r' && p[1] == '\n') {
            seg->break_len = 2;
            p += 2;
        } else if (*p == '\r' || *p == '\n') {
            seg->break_len = 1;
            ++p;
        }
        ++num;
    }
    return num;
}

/* The bounding box of non-transparent pixels inside the given area. The
 * returned box is empty when the area contains no ink at all. */
static InkBounds GetInkBounds(SDL_Surface *surface, int x0, int y0, int x1, int y1)
{
    InkBounds bounds;
    int x, y;

    x0 = SDL_max(x0, 0);
    y0 = SDL_max(y0, 0);
    x1 = SDL_min(x1, surface->w);
    y1 = SDL_min(y1, surface->h);

    bounds.x0 = INT_MAX;
    bounds.y0 = INT_MAX;
    bounds.x1 = -1;
    bounds.y1 = -1;

    for (y = y0; y < y1; ++y) {
        for (x = x0; x < x1; ++x) {
            Uint8 r, g, b, a;
            SDL_ReadSurfacePixel(surface, x, y, &r, &g, &b, &a);
            if (a != 0) {
                bounds.x0 = SDL_min(bounds.x0, x);
                bounds.y0 = SDL_min(bounds.y0, y);
                bounds.x1 = SDL_max(bounds.x1, x + 1);
                bounds.y1 = SDL_max(bounds.y1, y + 1);
            }
        }
    }
    return bounds;
}

/* Number of differing pixels between two equally sized areas. */
static int CountPixelDiffs(SDL_Surface *a, int ax, int ay, SDL_Surface *b, int bx, int by, int w, int h)
{
    int diffs = 0;
    int x, y;

    for (y = 0; y < h; ++y) {
        for (x = 0; x < w; ++x) {
            Uint8 ar, ag, ab, aa;
            Uint8 br, bg, bb, ba;

            SDL_ReadSurfacePixel(a, ax + x, ay + y, &ar, &ag, &ab, &aa);
            SDL_ReadSurfacePixel(b, bx + x, by + y, &br, &bg, &bb, &ba);
            if (ar != br || ag != bg || ab != bb || aa != ba) {
                ++diffs;
            }
        }
    }
    return diffs;
}

/* Rasterize a laid out text object to a new RGBA surface. */
static SDL_Surface *RenderText(TTF_Text *text)
{
    SDL_Surface *surface;
    int w = 0, h = 0;

    if (!TTF_GetTextSize(text, &w, &h) || w <= 0 || h <= 0) {
        return NULL;
    }
    surface = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGBA32);
    if (!surface) {
        return NULL;
    }
    if (!SDL_FillSurfaceRect(surface, NULL, 0) ||
        !TTF_DrawSurfaceText(text, 0, 0, surface)) {
        SDL_DestroySurface(surface);
        return NULL;
    }
    return surface;
}

/* Width of a source line rendered on its own, unwrapped. */
static int NaturalWidth(const char *text, int length)
{
    int w = 0, h = 0;

    if (!TTF_GetStringSize(font, text, (size_t)length, &w, &h)) {
        return 0;
    }
    return w;
}

/* Widest of the source lines, split on hard breaks. This is the wrap width
 * at which every line still fits on a single image row and the widest line
 * exactly fills the card, so the manual break that follows it lands on the
 * width limit. */
static int WidestLine(const char *src)
{
    Segment segments[MAX_SEGMENTS];
    char storage[512];
    int num_segments;
    int widest = 0;
    int i;

    num_segments = SplitLines(src, segments, MAX_SEGMENTS, storage);
    for (i = 0; i < num_segments; ++i) {
        int w = NaturalWidth(segments[i].text, segments[i].text_len);
        if (w > widest) {
            widest = w;
        }
    }
    return widest;
}

/* Lay out one source string at the given wrap width and verify, for every
 * source line:
 *
 *   - the card has as many lines as the source has, and the expected height;
 *   - line `i` covers source line `i` and the lines partition the source;
 *   - line `i` is placed at its own row of the image;
 *   - the ink of that row is exactly the ink of a stand-alone rendering of
 *     the line's source bytes, so no glyph of one line leaks into another
 *     row and a blank source line leaves its row empty.
 *
 * `wrap` of 0 means wrapping on newline characters only. */
static void CheckLayout(const char *name, const char *src, int wrap)
{
    Segment segments[MAX_SEGMENTS];
    char storage[512];
    int num_segments;
    int font_height = TTF_GetFontHeight(font);
    int lineskip = TTF_GetFontLineSkip(font);
    int row_height = SDL_max(font_height, lineskip);
    int expected_height;
    TTF_Text *text;
    SDL_Surface *canvas;
    int w = 0, h = 0;
    int i;

    num_segments = SplitLines(src, segments, MAX_SEGMENTS, storage);
    expected_height = row_height + lineskip * (num_segments - 1);

    text = TTF_CreateText(engine, font, src, 0);
    CHECK(text != NULL, "%s: TTF_CreateText failed: %s", name, SDL_GetError());
    if (!text) {
        return;
    }

    CHECK(TTF_SetTextWrapWidth(text, wrap), "%s: TTF_SetTextWrapWidth(%d) failed: %s", name, wrap, SDL_GetError());
    CHECK(TTF_UpdateText(text), "%s: TTF_UpdateText failed: %s", name, SDL_GetError());

    CHECK(text->num_lines == num_segments,
          "%s: laid out %d line(s), the source text has %d",
          name, text->num_lines, num_segments);
    CHECK(TTF_GetTextSize(text, &w, &h), "%s: TTF_GetTextSize failed: %s", name, SDL_GetError());

    if (wrap > 0) {
        CHECK(w > 0 && w <= wrap,
              "%s: image width is %d, expected a positive width no wider than the wrap limit %d",
              name, w, wrap);
    } else {
        CHECK(w > 0, "%s: image has no width", name);
    }
    CHECK(h == expected_height,
          "%s: image height is %d, expected %d for %d line(s) of %d pixels",
          name, h, expected_height, num_segments, lineskip);

    /* Measuring the same source through the wrapped-size entry point must
     * agree with the laid out text, so a card can be sized without
     * rasterizing it first. */
    {
        int mw = 0, mh = 0;
        CHECK(TTF_GetStringSizeWrapped(font, src, 0, wrap, &mw, &mh),
              "%s: TTF_GetStringSizeWrapped failed: %s", name, SDL_GetError());
        CHECK(mw == w && mh == h,
              "%s: TTF_GetStringSizeWrapped reports %dx%d, the laid out text is %dx%d",
              name, mw, mh, w, h);
    }

    canvas = RenderText(text);
    CHECK(canvas != NULL, "%s: failed to rasterize the text: %s", name, SDL_GetError());
    if (!canvas) {
        TTF_DestroyText(text);
        return;
    }

    for (i = 0; i < num_segments; ++i) {
        const Segment *segment = &segments[i];
        TTF_SubString substring;
        int band_y = i * lineskip;
        int band_h = SDL_min(row_height, h - band_y);
        int visible_len;
        InkBounds band_ink;

        CHECK(TTF_GetTextSubStringForLine(text, i, &substring) != false,
              "%s: TTF_GetTextSubStringForLine(%d) failed: %s", name, i, SDL_GetError());
        CHECK(substring.rect.y == band_y,
              "%s: line %d is placed at y=%d instead of its own row at y=%d",
              name, i, substring.rect.y, band_y);

        /* Line `i` starts with the source text of segment `i`. */
        visible_len = substring.length;
        while (visible_len > 0 &&
               (src[substring.offset + visible_len - 1] == '\r' ||
                src[substring.offset + visible_len - 1] == '\n')) {
            --visible_len;
        }
        CHECK(visible_len == segment->text_len,
              "%s: line %d contains %d visible byte(s), expected %d (\"%s\")",
              name, i, visible_len, segment->text_len, segment->text);
        CHECK(SDL_strncmp(src + substring.offset, segment->text, (size_t)visible_len) == 0,
              "%s: line %d does not start with its source text \"%s\"",
              name, i, segment->text);

        /* The lines must partition the whole source text. */
        CHECK(substring.offset == segment->offset,
              "%s: line %d starts at source offset %d, expected %d",
              name, i, substring.offset, segment->offset);

        if (i + 1 < num_segments) {
            TTF_SubString next;
            CHECK(TTF_GetTextSubStringForLine(text, i + 1, &next),
                  "%s: TTF_GetTextSubStringForLine(%d) failed: %s", name, i + 1, SDL_GetError());
            CHECK(substring.offset + substring.length == next.offset,
                  "%s: line %d covers source [%d,%d), line %d starts at %d, leaving a gap",
                  name, i, substring.offset, substring.offset + substring.length,
                  i + 1, next.offset);
        } else {
            CHECK(substring.offset + substring.length == (int)SDL_strlen(src),
                  "%s: the last line ends at source offset %d, the text is %d bytes",
                  name, substring.offset + substring.length, (int)SDL_strlen(src));
        }

        if (band_h <= 0) {
            CHECK(false, "%s: image has no room for line %d at y=%d", name, i, band_y);
            continue;
        }

        band_ink = GetInkBounds(canvas, 0, band_y, w, band_y + band_h);

        if (segment->text_len == 0) {
            CHECK(InkBoundsEmpty(band_ink),
                  "%s: blank line %d has ink in [%d..%d) x [%d..%d)",
                  name, i, band_ink.x0, band_ink.x1, band_ink.y0, band_ink.y1);
        } else {
            TTF_Text *line_text;
            SDL_Surface *line_surface;
            InkBounds line_ink;
            int lw = 0, lh = 0;

            line_text = TTF_CreateText(engine, font, segment->text, (size_t)segment->text_len);
            CHECK(line_text != NULL, "%s: line %d: TTF_CreateText failed: %s", name, i, SDL_GetError());
            if (line_text) {
                CHECK(TTF_GetTextSize(line_text, &lw, &lh),
                      "%s: line %d: TTF_GetTextSize failed: %s", name, i, SDL_GetError());
                line_surface = RenderText(line_text);
                CHECK(line_surface != NULL,
                      "%s: line %d: failed to rasterize the source range: %s", name, i, SDL_GetError());
                if (line_surface) {
                    line_ink = GetInkBounds(line_surface, 0, 0, lw, lh);

                    CHECK(lw <= w,
                          "%s: line %d is %d px wide but the image is only %d px wide",
                          name, i, lw, w);
                    CHECK(lh <= band_h,
                          "%s: line %d is %d px tall but its row is only %d px tall",
                          name, i, lh, band_h);
                    if (lw <= w && lh <= band_h) {
                        int diffs = CountPixelDiffs(canvas, 0, band_y, line_surface, 0, 0, lw, lh);
                        CHECK(diffs == 0,
                              "%s: line %d has %d pixel(s) different from a stand-alone rendering of its source range",
                              name, i, diffs);
                        CHECK(band_ink.x0 == line_ink.x0 &&
                              band_ink.x1 == line_ink.x1 &&
                              band_ink.y0 - band_y == line_ink.y0 &&
                              band_ink.y1 - band_y == line_ink.y1,
                              "%s: line %d ink is [%d..%d) x [%d..%d); its source range renders at [%d..%d) x [%d..%d)",
                              name, i,
                              band_ink.x0, band_ink.x1, band_ink.y0 - band_y, band_ink.y1 - band_y,
                              line_ink.x0, line_ink.x1, line_ink.y0, line_ink.y1);
                    }
                    SDL_DestroySurface(line_surface);
                }
                TTF_DestroyText(line_text);
            }
        }
    }

    SDL_DestroySurface(canvas);
    TTF_DestroyText(text);
}

/* Run CheckLayout against the wrap configurations that matter for hard
 * breaks: wrap on newlines only, a width the lines never reach, and a width
 * equal to the widest line so that the manual break that follows it lands
 * exactly on the limit. */
static void CheckAllWrapModes(const char *name, const char *src)
{
    int widths[3];
    const char *labels[3] = { "newline wrap", "wide wrap", "break at limit" };
    int i;

    widths[0] = 0;
    widths[1] = 1000;
    widths[2] = WidestLine(src);

    CHECK(widths[2] > 0, "%s: could not measure the widest line", name);
    for (i = 0; i < 3; ++i) {
        char full[128];
        SDL_snprintf(full, sizeof(full), "%s, %s (%d)", name, labels[i], widths[i]);
        CheckLayout(full, src, widths[i]);
    }
}

/* Every break spelling must split one line into exactly two. */
static void CheckBreakSpellings(void)
{
    static const char *const breaks[] = { "\r", "\n", "\r\n" };
    static const char *const names[] = { "CR", "LF", "CRLF" };
    size_t i;

    for (i = 0; i < SDL_arraysize(breaks); ++i) {
        char src[64];
        char name[96];

        SDL_snprintf(src, sizeof(src), "ALPHA%sBETA", breaks[i]);
        SDL_snprintf(name, sizeof(name), "%s break", names[i]);
        CheckAllWrapModes(name, src);
    }
}

/* Consecutive breaks leave an empty line in the card instead of being
 * collapsed into one break. */
static void CheckBlankLines(void)
{
    static const char *const breaks[] = { "\r", "\n", "\r\n" };
    static const char *const names[] = { "CR", "LF", "CRLF" };
    size_t i;

    for (i = 0; i < SDL_arraysize(breaks); ++i) {
        char src[64];
        char name[96];

        SDL_snprintf(src, sizeof(src), "ALPHA%s%sBETA", breaks[i], breaks[i]);
        SDL_snprintf(name, sizeof(name), "%s blank line", names[i]);
        CheckAllWrapModes(name, src);
    }
}

/* A break at the very beginning of the text is a blank first line, not
 * something to discard. */
static void CheckLeadingBlankLine(void)
{
    static const char *const breaks[] = { "\r", "\n", "\r\n" };
    static const char *const names[] = { "CR", "LF", "CRLF" };
    size_t i;

    for (i = 0; i < SDL_arraysize(breaks); ++i) {
        char src[64];
        char name[96];

        SDL_snprintf(src, sizeof(src), "%sALPHA%sBETA", breaks[i], breaks[i]);
        SDL_snprintf(name, sizeof(name), "%s leading blank line", names[i]);
        CheckAllWrapModes(name, src);
    }
}

/* Several intentional blank lines in a row are all preserved. */
static void CheckConsecutiveBlankLines(void)
{
    static const char *const breaks[] = { "\r", "\n", "\r\n" };
    static const char *const names[] = { "CR", "LF", "CRLF" };
    size_t i;

    for (i = 0; i < SDL_arraysize(breaks); ++i) {
        char src[64];
        char name[96];

        SDL_snprintf(src, sizeof(src), "TOP%s%s%sBOTTOM", breaks[i], breaks[i], breaks[i]);
        SDL_snprintf(name, sizeof(name), "%s consecutive blank lines", names[i]);
        CheckAllWrapModes(name, src);
    }
}

/* A card pasted from an editor: paragraphs separated by a hard break, blank
 * lines left on purpose, and the widest paragraph exactly filling the wrap
 * width. */
static void CheckPastedParagraphs(void)
{
    static const char *const paragraphs[] = {
        "Title line",
        "",
        "The quick brown fox",
        "jumps over",
        "",
        "End"
    };
    static const char *const breaks[] = { "\r", "\n", "\r\n" };
    static const char *const names[] = { "CR", "LF", "CRLF" };
    size_t i;

    for (i = 0; i < SDL_arraysize(breaks); ++i) {
        char src[256];
        char name[96];
        size_t used = 0;
        size_t p;

        for (p = 0; p < SDL_arraysize(paragraphs); ++p) {
            const char *part = paragraphs[p];
            int part_len = (int)SDL_strlen(part);

            SDL_memcpy(src + used, part, (size_t)part_len);
            used += (size_t)part_len;
            if (p + 1 < SDL_arraysize(paragraphs)) {
                size_t brk_len = SDL_strlen(breaks[i]);
                SDL_memcpy(src + used, breaks[i], brk_len);
                used += brk_len;
            }
        }
        src[used] = '\0';

        SDL_snprintf(name, sizeof(name), "pasted paragraphs (%s)", names[i]);
        CheckAllWrapModes(name, src);
    }
}

int main(int argc, char *argv[])
{
    if (argc < 2) {
        SDL_Log("usage: %s <font-file>", argv[0]);
        return 2;
    }

    if (!TTF_Init()) {
        SDL_Log("TTF_Init failed: %s", SDL_GetError());
        return 2;
    }
    font = TTF_OpenFont(argv[1], 24.0f);
    if (!font) {
        SDL_Log("TTF_OpenFont(%s) failed: %s", argv[1], SDL_GetError());
        TTF_Quit();
        return 2;
    }
    engine = TTF_CreateSurfaceTextEngine();
    if (!engine) {
        SDL_Log("TTF_CreateSurfaceTextEngine failed: %s", SDL_GetError());
        TTF_CloseFont(font);
        TTF_Quit();
        return 2;
    }

    CheckBreakSpellings();
    CheckBlankLines();
    CheckLeadingBlankLine();
    CheckConsecutiveBlankLines();
    CheckPastedParagraphs();

    TTF_DestroySurfaceTextEngine(engine);
    TTF_CloseFont(font);
    TTF_Quit();

    if (failures > 0) {
        SDL_Log("%d of %d check(s) FAILED", failures, checks);
        return 1;
    }
    SDL_Log("all %d checks passed", checks);
    return 0;
}
