/*
  Integration tests for bitmap text generation from length-delimited UTF-8
  labels that contain damaged bytes.

  Rule under test: every byte of the label that cannot be consumed as part
  of a valid UTF-8 sequence is drawn as one replacement character (U+FFFD).
  Layout, selection geometry and rasterization of a damaged label must
  behave exactly as if the label had been that valid replacement string.

  This test is standalone: it takes the path of a font file as its only
  argument and exits with a non-zero status if any check fails.
*/

#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>

static int failures = 0;

#define CHECK(cond, ...)                        \
    do {                                        \
        if (!(cond)) {                          \
            SDL_Log("FAIL %s:%d:", __FILE__, __LINE__); \
            SDL_Log(__VA_ARGS__);               \
            ++failures;                         \
        }                                       \
    } while (0)

/* Re-encode a possibly damaged label as valid UTF-8. SDL_StepUTF8() reports
 * one U+FFFD (SDL_INVALID_UNICODE_CODEPOINT) per byte it cannot consume,
 * which is exactly the rule the renderer is expected to apply, so the
 * result is the reference string the damaged label must render as. */
static char *MakeReference(const char *label, size_t len, size_t *ref_len)
{
    char *buf = (char *)SDL_malloc(len * 3 + 1);
    char *dst = buf;
    const char *p = label;
    size_t left = len;

    if (!buf) {
        return NULL;
    }
    while (left > 0) {
        Uint32 cp = SDL_StepUTF8(&p, &left);
        dst = SDL_UCS4ToUTF8(cp, dst);
    }
    *dst = '\0';
    *ref_len = (size_t)(dst - buf);
    return buf;
}

typedef struct Fixture
{
    char *ref;          /* valid replacement string for the damaged label */
    size_t ref_len;
    TTF_Text *broken;   /* text object built from the damaged label */
    TTF_Text *valid;    /* text object built from the reference string */
    int w, h;           /* visible size of the damaged label */
} Fixture;

static bool MakeFixture(TTF_TextEngine *engine, TTF_Font *font,
                        const char *name, const char *label, size_t len,
                        Fixture *fx)
{
    int vw = 0, vh = 0;

    SDL_zerop(fx);
    fx->ref = MakeReference(label, len, &fx->ref_len);
    fx->broken = TTF_CreateText(engine, font, label, len);
    fx->valid = TTF_CreateText(engine, font, fx->ref, fx->ref_len);
    if (!fx->ref || !fx->broken || !fx->valid) {
        CHECK(false, "%s: failed to create text objects: %s", name, SDL_GetError());
        return false;
    }

    /* The damaged label and its replacement reference must measure the
     * same: the replacement characters occupy real, identical width. */
    CHECK(TTF_GetTextSize(fx->broken, &fx->w, &fx->h), "%s: TTF_GetTextSize: %s", name, SDL_GetError());
    CHECK(TTF_GetTextSize(fx->valid, &vw, &vh), "%s: TTF_GetTextSize: %s", name, SDL_GetError());
    CHECK(fx->w == vw, "%s: visible width of damaged label is %d, replacement reference is %d", name, fx->w, vw);
    CHECK(fx->h == vh, "%s: visible height of damaged label is %d, replacement reference is %d", name, fx->h, vh);
    CHECK(fx->w > 0 && fx->h > 0, "%s: label has no visible extent", name);
    return true;
}

static void FreeFixture(Fixture *fx)
{
    TTF_DestroyText(fx->broken);
    TTF_DestroyText(fx->valid);
    SDL_free(fx->ref);
}

static SDL_Surface *Render(TTF_Text *text, int w, int h)
{
    SDL_Surface *surface = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGBA32);
    if (!surface) {
        return NULL;
    }
    SDL_FillSurfaceRect(surface, NULL, 0);
    if (!TTF_DrawSurfaceText(text, 0, 0, surface)) {
        SDL_DestroySurface(surface);
        return NULL;
    }
    return surface;
}

/* The bitmap generated for the damaged label must be pixel-identical to
 * the bitmap of the valid replacement string. */
static void CheckSamePixels(const char *name, TTF_Text *broken, TTF_Text *valid, int w, int h)
{
    SDL_Surface *sa = Render(broken, w, h);
    SDL_Surface *sb = Render(valid, w, h);
    int x, y, mismatched = 0;

    if (!sa || !sb) {
        CHECK(false, "%s: failed to rasterize text: %s", name, SDL_GetError());
        goto done;
    }
    for (y = 0; y < h; ++y) {
        for (x = 0; x < w; ++x) {
            Uint8 ra, ga, ba, aa, rb, gb, bb, ab;
            SDL_ReadSurfacePixel(sa, x, y, &ra, &ga, &ba, &aa);
            SDL_ReadSurfacePixel(sb, x, y, &rb, &gb, &bb, &ab);
            if (ra != rb || ga != gb || ba != bb || aa != ab) {
                ++mismatched;
            }
        }
    }
    CHECK(mismatched == 0, "%s: bitmap of damaged label differs from replacement reference in %d pixels", name, mismatched);

done:
    SDL_DestroySurface(sa);
    SDL_DestroySurface(sb);
}

static bool RectHasInk(SDL_Surface *surface, SDL_Rect rect)
{
    SDL_Rect bounds = { 0, 0, surface->w, surface->h };
    SDL_Rect clip;
    int x, y;

    if (!SDL_GetRectIntersection(&bounds, &rect, &clip)) {
        return false;
    }
    for (y = clip.y; y < clip.y + clip.h; ++y) {
        for (x = clip.x; x < clip.x + clip.w; ++x) {
            Uint8 r, g, b, a;
            SDL_ReadSurfacePixel(surface, x, y, &r, &g, &b, &a);
            if (a != 0) {
                return true;
            }
        }
    }
    return false;
}

/* Damaged bytes in the middle of a label: the replacement characters must
 * take up real outline width so that the legal text after the damaged run
 * is pushed to the same position as in the replacement reference. */
static void TestDamagedRunInMiddle(TTF_TextEngine *engine, TTF_Font *font)
{
    static const struct
    {
        const char *name;
        const char *label;
        size_t len;
        int after;      /* byte offset of the first legal char after the damaged run */
        int ref_after;  /* byte offset of the same char in the reference string */
    } cases[] = {
        /* "AB" <FF FE> "CD" -> "AB" U+FFFD U+FFFD "CD" */
        { "two bad bytes", "AB\xFF\xFE" "CD", 6, 4, 8 },
        /* "AB" <F0 9F> "CD": truncated 4-byte sequence before legal text */
        { "truncated sequence", "AB\xF0\x9F" "CD", 6, 4, 8 },
        /* "A" <80> "B": lone continuation byte */
        { "lone continuation", "A\x80" "B", 3, 2, 4 },
    };
    size_t i;

    for (i = 0; i < SDL_arraysize(cases); ++i) {
        Fixture fx;
        TTF_SubString sub_after, sub_ref_after, sub_before;

        if (!MakeFixture(engine, font, cases[i].name, cases[i].label, cases[i].len, &fx)) {
            continue;
        }
        CheckSamePixels(cases[i].name, fx.broken, fx.valid, fx.w, fx.h);

        /* The legal text after the damaged run starts at the same x as in
         * the reference string, and to the right of the last replacement
         * glyph: the replacement outlines extend all the way to it. */
        CHECK(TTF_GetTextSubString(fx.broken, cases[i].after, &sub_after), "%s: TTF_GetTextSubString: %s", cases[i].name, SDL_GetError());
        CHECK(TTF_GetTextSubString(fx.valid, cases[i].ref_after, &sub_ref_after), "%s: TTF_GetTextSubString: %s", cases[i].name, SDL_GetError());
        CHECK(TTF_GetTextSubString(fx.broken, cases[i].after - 1, &sub_before), "%s: TTF_GetTextSubString: %s", cases[i].name, SDL_GetError());
        CHECK(sub_after.rect.x == sub_ref_after.rect.x,
              "%s: legal text after damaged run starts at x=%d, replacement reference starts at x=%d",
              cases[i].name, sub_after.rect.x, sub_ref_after.rect.x);
        CHECK(sub_after.rect.x > sub_before.rect.x,
              "%s: replacement glyphs occupy no width before the legal text (x=%d after x=%d)",
              cases[i].name, sub_after.rect.x, sub_before.rect.x);

        FreeFixture(&fx);
    }
}

/* Damaged bytes at the end of a label: the trailing replacement characters
 * must still occupy their image position, and the selection geometry must
 * map back to the damaged source bytes. */
static void TestDamagedRunAtEnd(TTF_TextEngine *engine, TTF_Font *font)
{
    static const struct
    {
        const char *name;
        const char *label;
        size_t len;
        int run_offset; /* byte offset of the damaged run */
        int run_len;    /* length of the damaged run in bytes */
    } cases[] = {
        /* "XYZ" <FF FE>: two bad bytes at the very end */
        { "bad bytes at end", "XYZ\xFF\xFE", 5, 3, 2 },
        /* "Q" <E2 82>: truncated 3-byte sequence at the end */
        { "truncated sequence at end", "Q\xE2\x82", 3, 1, 2 },
        /* "end" <C3>: lone lead byte at the end */
        { "lone lead byte at end", "end\xC3", 4, 3, 1 },
        /* Label is a length-delimited slice: only "Hi" <C3> is the label,
         * the bytes after it must not be consumed. */
        { "length-delimited slice", "Hi\xC3" "THERE", 3, 2, 1 },
    };
    size_t i;

    for (i = 0; i < SDL_arraysize(cases); ++i) {
        Fixture fx;
        TTF_SubString sub;
        TTF_SubString sub_ref;
        TTF_SubString end;
        TTF_SubString hit;
        TTF_SubString **range;
        TTF_SubString **range_ref;
        SDL_Surface *surface;
        int last, off, prev_x, count = 0, count_ref = 0;

        if (!MakeFixture(engine, font, cases[i].name, cases[i].label, cases[i].len, &fx)) {
            continue;
        }
        CheckSamePixels(cases[i].name, fx.broken, fx.valid, fx.w, fx.h);

        last = (int)cases[i].len - 1;

        /* The final damaged byte is part of a substring whose replacement
         * glyph sits exactly where the valid replacement string places it:
         * even at the end of the label it occupies its image position. */
        CHECK(TTF_GetTextSubString(fx.broken, last, &sub), "%s: TTF_GetTextSubString: %s", cases[i].name, SDL_GetError());
        CHECK(sub.offset <= last && last < sub.offset + sub.length,
              "%s: substring [%d,%d) does not cover last byte offset %d",
              cases[i].name, sub.offset, sub.offset + sub.length, last);
        CHECK(sub.rect.w > 0, "%s: final replacement glyph has no width", cases[i].name);
        CHECK(TTF_GetTextSubString(fx.valid, (int)fx.ref_len - 1, &sub_ref), "%s: TTF_GetTextSubString: %s", cases[i].name, SDL_GetError());
        CHECK(sub.rect.x == sub_ref.rect.x && sub.rect.y == sub_ref.rect.y &&
              sub.rect.w == sub_ref.rect.w && sub.rect.h == sub_ref.rect.h,
              "%s: final replacement glyph at [%d,%d %dx%d], replacement reference at [%d,%d %dx%d]",
              cases[i].name, sub.rect.x, sub.rect.y, sub.rect.w, sub.rect.h,
              sub_ref.rect.x, sub_ref.rect.y, sub_ref.rect.w, sub_ref.rect.h);
        CHECK(sub.rect.x >= 0 && sub.rect.x + sub.rect.w <= fx.w,
              "%s: final replacement glyph [%d,%d] escapes the bitmap width %d",
              cases[i].name, sub.rect.x, sub.rect.x + sub.rect.w, fx.w);

        /* The end of the label is a zero-length substring carrying the
         * end-of-text flag, positioned past the final replacement glyph. */
        CHECK(TTF_GetTextSubString(fx.broken, (int)cases[i].len, &end), "%s: TTF_GetTextSubString: %s", cases[i].name, SDL_GetError());
        CHECK(end.offset == (int)cases[i].len && end.length == 0,
              "%s: end-of-text substring is [%d,%d), expected zero length at %d",
              cases[i].name, end.offset, end.offset + end.length, (int)cases[i].len);
        CHECK((end.flags & TTF_SUBSTRING_TEXT_END) != 0,
              "%s: end-of-text substring lacks TTF_SUBSTRING_TEXT_END", cases[i].name);
        CHECK(end.rect.x >= sub.rect.x,
              "%s: end-of-text position x=%d is before the final replacement glyph at x=%d",
              cases[i].name, end.rect.x, sub.rect.x);

        /* Every damaged byte advances the pen: one replacement glyph each,
         * at the same position as the matching U+FFFD in the reference. */
        prev_x = -1;
        for (off = 0; off < cases[i].run_len; ++off) {
            TTF_SubString step, step_ref;
            CHECK(TTF_GetTextSubString(fx.broken, cases[i].run_offset + off, &step), "%s: TTF_GetTextSubString: %s", cases[i].name, SDL_GetError());
            CHECK(step.rect.x > prev_x,
                  "%s: damaged byte %d of the trailing run does not advance the pen (x=%d, previous x=%d)",
                  cases[i].name, off, step.rect.x, prev_x);
            prev_x = step.rect.x;
            CHECK(TTF_GetTextSubString(fx.valid, cases[i].run_offset + 3 * off, &step_ref), "%s: TTF_GetTextSubString: %s", cases[i].name, SDL_GetError());
            CHECK(step.rect.x == step_ref.rect.x && step.rect.w == step_ref.rect.w,
                  "%s: replacement glyph %d at [%d,%d], replacement reference at [%d,%d]",
                  cases[i].name, off, step.rect.x, step.rect.w, step_ref.rect.x, step_ref.rect.w);
        }

        /* A point inside the final replacement glyph maps back to a
         * substring covering the final damaged source byte. */
        CHECK(TTF_GetTextSubStringForPoint(fx.broken, sub.rect.x + sub.rect.w / 2, fx.h / 2, &hit),
              "%s: TTF_GetTextSubStringForPoint: %s", cases[i].name, SDL_GetError());
        CHECK(hit.offset <= last && last < hit.offset + hit.length,
              "%s: point inside final replacement glyph maps to [%d,%d), expected to cover byte %d",
              cases[i].name, hit.offset, hit.offset + hit.length, last);

        /* Selecting the damaged source bytes yields rectangles that stay
         * inside the bitmap and match the selection of the corresponding
         * U+FFFD bytes in the replacement reference. */
        range = TTF_GetTextSubStringsForRange(fx.broken, cases[i].run_offset, cases[i].run_len, &count);
        CHECK(range != NULL && count >= 1, "%s: TTF_GetTextSubStringsForRange returned nothing", cases[i].name);
        range_ref = TTF_GetTextSubStringsForRange(fx.valid, cases[i].run_offset, (int)fx.ref_len - cases[i].run_offset, &count_ref);
        CHECK(range_ref != NULL && count_ref >= 1, "%s: TTF_GetTextSubStringsForRange on reference returned nothing", cases[i].name);
        if (range && count >= 1 && range_ref && count_ref >= 1) {
            TTF_SubString *tail = range[count - 1];
            TTF_SubString *tail_ref = range_ref[count_ref - 1];
            CHECK(tail->rect.x >= 0 && tail->rect.x + tail->rect.w <= fx.w,
                  "%s: selection [%d,%d] escapes the bitmap width %d",
                  cases[i].name, tail->rect.x, tail->rect.x + tail->rect.w, fx.w);
            CHECK(tail->rect.x == tail_ref->rect.x && tail->rect.w == tail_ref->rect.w,
                  "%s: selection of trailing damaged bytes is [%d,%d], replacement reference selects [%d,%d]",
                  cases[i].name, tail->rect.x, tail->rect.w, tail_ref->rect.x, tail_ref->rect.w);
        }
        SDL_free(range);
        SDL_free(range_ref);

        /* The trailing replacement glyph is actually rasterized at its
         * position at the end of the bitmap. */
        surface = Render(fx.broken, fx.w, fx.h);
        CHECK(surface != NULL, "%s: failed to rasterize text: %s", cases[i].name, SDL_GetError());
        if (surface) {
            CHECK(RectHasInk(surface, sub.rect),
                  "%s: no ink where the trailing replacement glyph should be ([%d,%d %dx%d])",
                  cases[i].name, sub.rect.x, sub.rect.y, sub.rect.w, sub.rect.h);
            SDL_DestroySurface(surface);
        }

        FreeFixture(&fx);
    }
}

int main(int argc, char *argv[])
{
    TTF_Font *font;
    TTF_TextEngine *engine;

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

    TestDamagedRunInMiddle(engine, font);
    TestDamagedRunAtEnd(engine, font);

    TTF_DestroySurfaceTextEngine(engine);
    TTF_CloseFont(font);
    TTF_Quit();

    if (failures > 0) {
        SDL_Log("%d check(s) FAILED", failures);
        return 1;
    }
    SDL_Log("all checks passed");
    return 0;
}
