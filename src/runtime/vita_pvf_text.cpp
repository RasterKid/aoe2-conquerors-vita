// src/runtime/vita_pvf_text.cpp -- the Vita's own system font as the port's
// glyph rasteriser.
//
// src/runtime/gdi_text.cpp draws the guest's TextOutA runs into the 8-bit
// surface that owns the DC. It used the 8x16 bitmap font of the on-screen
// keyboard, which is why AoE's labels look blocky. This unit rasterises the
// SAME cell from the console's own Latin font (ScePvf, no font file needed)
// and hands back one 8-bit coverage bitmap per printable character.
//
// The caller keeps the guest's layout (8 px advance, 16 px line) and only
// replaces the shape of each glyph, so GetTextExtentPoint32A stays correct.
//
// D2_PVF=0 in env.txt is read by the caller and skips this unit entirely.
// Any failure here returns 0 once and for all: the caller then draws the old
// bitmap font, so a console without ScePvf loses the look, never the game.
#include <cstdint>
#include <cstdio>
#include <cstring>

// The port's progress log (boot_progress.txt). Weak: a host build still links.
extern "C" void wx86_vita_progress_c(const char* msg) __attribute__((weak));

namespace {

int g_lines = 0;
void say(const char* m) {                      // at most 4 lines, ever
    if (g_lines >= 4 || !wx86_vita_progress_c || !m) return;
    ++g_lines;
    wx86_vita_progress_c(m);
}

} // namespace

#if defined(__vita__)

#include <psp2/pvf.h>
#include <cstdlib>

namespace {

// One cached glyph. cov is pitch(32) bytes per row, 24 rows: the caller's own
// buffer size, so a glyph never has to be re-read from the system font twice.
struct Glyph {
    int w, h, dx, dy;
    bool on;
    uint8_t cov[32 * 24];
};

ScePvfLibId  g_lib = nullptr;
ScePvfFontId g_font = nullptr;
int g_state = 0;                               // 0 untried, 1 ready, -1 dead
int g_cellW = 0, g_cellH = 0;                  // size the font was opened at

// Embolden rate handed to the system font (scePvfSetEmboldenRate, range
// -20..40). D2_PVF_BOLD=<n>, default 5: the 19:50 screenshots show 1 px stems
// in the 8x16 cell, so every curve pixel that loses the threshold breaks the
// letter. The rasteriser thickens the stroke itself, with the right shapes.
// 0 = off (and the old right-pixel rule in gdi_text.cpp returns).
float bold_rate() {
    static const float v = []{ const char* e = std::getenv("D2_PVF_BOLD");
                               if (!e || !*e) return 5.0f;
                               float f = (float)std::atof(e);
                               if (f < -20.f) f = -20.f;
                               if (f > 40.f) f = 40.f;
                               return f; }();
    return v;
}
float g_boldApplied = 0.f;                     // rate the font really took (0 = none)

void* pvf_alloc(ScePvfPointer, ScePvfU32 size) { return std::malloc(size); }
void* pvf_realloc(ScePvfPointer, ScePvfPointer old, ScePvfU32 size) {
    return std::realloc(old, (size_t)size);
}
void pvf_free(ScePvfPointer, ScePvfPointer p) { std::free(p); }

void fail(const char* what, ScePvfError e) {
    g_state = -1;
    char m[128];
    std::snprintf(m, sizeof m, "texte: police Vita indisponible (%s=0x%08x)", what,
                  (unsigned)e);
    say(m);
}

// scePvfSetCharSize takes POINTS at the library's 128 dpi (the libvita2d
// setup): the 2026-12-15 16:17 log shows an 8x14 request rasterising 'H' to
// 9x20 px, so every descender was taller than the 24-row coverage buffer and
// the 12-bad-glyph rule dropped the whole font. 72/128 turns the caller's
// pixels into points: 8x14 -> 4.5x7.875, 'H' about 5x11 px.
const float kPvfPt = 72.0f / 128.0f;
ScePvfError set_cell(int cellW, int cellH) {
    return scePvfSetCharSize(g_font, (ScePvfFloat32)cellW * kPvfPt,
                             (ScePvfFloat32)cellH * kPvfPt);
}

// Opens the shared-memory Latin font once. cellW/cellH is the guest's cell in
// PIXELS; set_cell() converts them to the points the library expects.
bool open_font(int cellW, int cellH) {
    if (g_state == 1) return true;
    if (g_state == -1) return false;
    ScePvfInitRec init;
    std::memset(&init, 0, sizeof init);
    init.maxNumFonts = 1;
    init.allocFunc = pvf_alloc;
    init.reallocFunc = pvf_realloc;
    init.freeFunc = pvf_free;
    ScePvfError err = 0;
    g_lib = scePvfNewLib(&init, &err);
    if (!g_lib) { fail("scePvfNewLib", err); return false; }
    // The library's EM and resolution decide what scePvfSetCharSize means.
    // libvita2d, the reference PVF user, sets both before the first size; with
    // the defaults a small cell rasterises to nothing -- the 2026-12-15 log
    // reads "police Vita (ScePvf) ouverte, cellule 8x14 px" and then "sans
    // encre", so the font opened but every glyph came back empty.
    { ScePvfError e2 = scePvfSetEM(g_lib, 72.0f / (10.125f * 128.0f));
      if (e2 < 0) { fail("scePvfSetEM", e2); return false; } }
    { ScePvfError e2 = scePvfSetResolution(g_lib, 128.0f, 128.0f);
      if (e2 < 0) { fail("scePvfSetResolution", e2); return false; } }
    // No font file: firmware 3.60+ shares the system Latin font in memory.
    g_font = scePvfOpenDefaultLatinFontOnSharedMemory(g_lib, &err);
    if (!g_font) { fail("scePvfOpenDefaultLatinFontOnSharedMemory", err); return false; }
    if (set_cell(cellW, cellH) < 0) {
        fail("scePvfSetCharSize", err); return false;
    }
    const float br = bold_rate();
    const ScePvfError eb = scePvfSetEmboldenRate(g_font, br);
    g_boldApplied = (eb >= 0) ? br : 0.f;
    g_cellW = cellW; g_cellH = cellH;
    g_state = 1;
    char m[160];
    if (br != 0.f && eb < 0)
        std::snprintf(m, sizeof m,
                      "texte: police Vita (ScePvf) ouverte, cellule %dx%d px, gras %.1f refuse=0x%08x",
                      cellW, cellH, (double)br, (unsigned)eb);
    else
        std::snprintf(m, sizeof m, "texte: police Vita (ScePvf) ouverte, cellule %dx%d px, gras %.1f",
                      cellW, cellH, (double)br);
    say(m);
    return true;
}

// One rasterisation of `ch` into cov. The glyph is placed with its top-left
// corner at (0,0): the pen sits at (bearingX, bearingY) in 26.6, so the glyph's
// left edge lands on x=0 and its top on y=0. `rect` is the BUFFER size (32x24),
// not the glyph size -- libvita2d passes its whole atlas there. Returns the ink
// pixel count, or -1 when the font refuses the character.
int fetch(int ch, uint8_t* cov, int pitch, int w, int h, int bx, int by) {
    std::memset(cov, 0, (size_t)pitch * 24u);
    ScePvfUserImageBufferRec img;
    std::memset(&img, 0, sizeof img);
    img.pixelFormat = SCE_PVF_USERIMAGE_DIRECT8;   // 8-bit coverage, 255 = ink
    img.xPos64 = -(bx << 6);                      // glyph's left edge at x=0
    img.yPos64 =  (by << 6);                      // baseline: glyph's top at y=0
    img.rect.width  = 32;                         // the buffer, not the glyph
    img.rect.height = 24;
    img.bytesPerLine = (ScePvfU16)pitch;
    img.buffer = cov;
    if (scePvfGetCharGlyphImage(g_font, (ScePvfCharCode)ch, &img) < 0) return -1;
    int ink = 0;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            if (cov[(size_t)y * (size_t)pitch + (size_t)x] > 0x40) ++ink;
    return ink;
}

} // namespace

// Rate the font really took; 0 means the right-pixel bold in gdi_text.cpp stays.
extern "C" float d2v_pvf_bold_rate(void) { return g_boldApplied; }

extern "C" int d2v_pvf_glyph(int ch, int cellW, int cellH, uint8_t* cov, int pitch,
                             int* gw, int* gh, int* dx, int* dy) {
    if (!cov || !gw || !gh || !dx || !dy || pitch < 32) return 0;
    // Printable ASCII, plus the two marks of the game's copyright lines: 0xA9
    // (c) and 0xAE (R). The range test used to drop them and the 8x16 keyboard
    // font drew '?' for both (19:50 screenshots).
    const int slot = (ch >= 32 && ch < 127) ? ch - 32
                   : (ch == 0xA9) ? 96 : (ch == 0xAE) ? 97 : -1;
    if (slot < 0) return 0;
    if (!open_font(cellW, cellH)) return 0;
    if (g_cellW != cellW || g_cellH != cellH) {         // a caller changed the cell
        if (set_cell(cellW, cellH) < 0) return 0;
        g_cellW = cellW; g_cellH = cellH;
    }
    static Glyph tab[98];                              // ASCII + (c) + (R)
    Glyph& g = tab[slot];
    if (!g.on) {
        ScePvfCharInfo ci;
        std::memset(&ci, 0, sizeof ci);
        if (scePvfGetCharInfo(g_font, (ScePvfCharCode)ch, &ci) < 0) return 0;
        // The raster size is the IMAGE RECT, not bitmapWidth/Height: a vector
        // font reports 0 there, and the old code then took the blank-glyph
        // branch -- exactly the "sans encre" of the 2026-12-15 log. libvita2d
        // sizes its atlas from this rect.
        ScePvfIrect ir;
        std::memset(&ir, 0, sizeof ir);
        if (scePvfGetCharImageRect(g_font, (ScePvfCharCode)ch, &ir) < 0) return 0;
        const int w = (int)ir.width, h = (int)ir.height;
        // Bearings are 26.6 (libvita2d shifts them by 6); pixels here.
        const int bx = (int)(ci.glyphMetrics.horizontalBearingX64 >> 6);
        const int by = (int)(ci.glyphMetrics.horizontalBearingY64 >> 6);
        g.dx = bx;
        g.dy = (cellH - 3) - by;                        // 3 px of descender room
        if (w <= 0 || h <= 0) {                        // a blank glyph (space)
            g.w = 1; g.h = 1; std::memset(g.cov, 0, 1u * 32u);
        } else if (w > 32 || h > 24) {
            return 0;                                  // cannot fit the buffer
        } else {
            const int ink = fetch(ch, g.cov, 32, w, h, bx, by);
            if (ink < 0) return 0;
            // A NARROW glyph is a real glyph: at the 5x11 cell of the
            // 2026-12-15 17:10 run '-' is 3x1 and '.' is 2x2, and refusing
            // them made the caller count a "bad character" and drop the whole
            // font. Only a SINGLE pixel is the clipped image the old rule was
            // written for, and a one-ink-pixel box is still refused.
            if (w * h <= 1) return 0;
            if (ink <= 1 && w * h >= 18) return 0;
            g.w = w; g.h = h;
        }
        // Keep the ink inside the caller's line. dy comes from bitmapTop, and a
        // rasteriser that reports it in another unit (or with a different
        // baseline) must not put the glyph above the row, where the caller
        // clips it away and the label reads as empty.
        if (g.dy + g.h < 2) g.dy = 2 - g.h;
        if (g.dy > cellH - 2) g.dy = cellH - 2;
        g.on = true;
    }
    // The caller passed its OWN buffer and reads the ink from it. The glyph
    // used to be rasterised straight into the cache and never copied out, so
    // every caller read zeros: the 17:21 log has "bilan 100 appels, 0 px
    // d'encre" and NO text on the menu, and the 17:10 ink test only passed on
    // uninitialised stack bytes. The cache always uses pitch 32; copy the rows
    // out at the caller's pitch.
    for (int y = 0; y < g.h && y < 24; ++y)
        std::memcpy(cov + (size_t)y * (size_t)pitch, g.cov + (size_t)y * 32u, 32u);
    *gw = g.w; *gh = g.h; *dx = g.dx; *dy = g.dy;
    return 1;
}

#else   // host build (qemu-arm oracle, tests): no ScePvf, the caller keeps 8x16

extern "C" int d2v_pvf_glyph(int, int, int, uint8_t*, int, int*, int*, int*, int*) {
    return 0;
}
extern "C" float d2v_pvf_bold_rate(void) { return 0.f; }

#endif
