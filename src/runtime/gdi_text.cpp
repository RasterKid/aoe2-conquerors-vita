// src/runtime/gdi_text.cpp -- draw GDI text into the guest's own surface.
//
// Ghidra on EMPIRES2.EXE: FUN_00511b00(this, HDC hdc, int x, int y, COLORREF fg,
// COLORREF bg) is the one label drawer. It calls SetTextColor + TextOutA on the
// HDC it is given, twice when a shadow is on (x-1,y+1 in the other colour).
// That HDC comes from IDirectDrawSurface::GetDC (ddraw_emul m_sf_getdc), i.e.
// it belongs to a guest surface, so the text must be written into THAT
// surface's pixels: the guest blits it to the screen afterwards.
//
// The port has no TrueType engine (the install ships COPRGTL.TTF and friends),
// so this uses the 8x16 bitmap font the on-screen keyboard already carries.
// 8x16 matches what GetTextMetricsA and GetTextExtentPoint32A report to the
// guest (16 px high, 8 px advance), so the guest's own layout stays correct.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "platform/vita_kb.h"     // d2kb::glyph: 8x16 ASCII, MSB = column 0

// ---- native Vita font -------------------------------------------------------
// scePvf (the Vita's own font on shared memory) rasterises one character into
// a coverage bitmap. Defined in src/runtime/vita_pvf_text.cpp on the Vita;
// weak, so a host build links and simply keeps the 8x16 bitmap font.
extern "C" int d2v_pvf_glyph(int ch, int cellW, int cellH, uint8_t* cov, int pitch,
                             int* gw, int* gh, int* dx, int* dy) __attribute__((weak));
// Embolden rate the Vita font really took (vita_pvf_text.cpp). 0 = the font is
// not emboldened and put_cov keeps its own right-pixel bold. Weak: host = 0.
extern "C" float d2v_pvf_bold_rate(void) __attribute__((weak));

// Proportional text font: 95 glyphs of a Windows serif drawn at build time
// (tools/gdi_font_gen.ps1). The guest asks WINDOWS to draw these runs, and on a
// PC that is a Windows font -- the 2026-12-14 campaign screenshot is Times New
// Roman, while this port drew them all with its fixed 8x16 monospaced table.
// D2_GDIFONT=mono goes back to 8x16 for an A/B.
#include "platform/vita_gdi_font.h"

extern "C" uint8_t* ddraw_dc_target(uint32_t hdc, int* w, int* h, int* pitch,
                                    int* bpp, uint8_t* pal) __attribute__((weak));
extern "C" void wx86_vita_progress_c(const char* msg);
// Weak: a host build without the Vita presenter must still compile and link;
// the trigger then only writes its log line.
extern "C" void d2vita_osd_hide_on_text(void) __attribute__((weak));
// Weak, same reason: ddraw_emul.cpp presents the primary after a GDI paint on
// it (see ddraw_gdi_painted) so a screen the guest stopped presenting still
// shows what it drew.
extern "C" void ddraw_gdi_painted(uint32_t hdc) __attribute__((weak));

namespace {

// ---- start-text trigger ----------------------------------------------------
// The copyright line is painted by successive TextOutA runs and a run can be
// cut in the middle (the reference log's next line starts mid-word: "...
// protected by U.S. and international copyright l"). So the matcher keeps the
// tail of everything drawn and searches the joined text, never one run alone.
// One shot per session: the same line is drawn twice (shadow + colour) and
// again on the second logo screen.
const char kWatched[] = "1997 Microsoft Corporation. All rights reserved.";
char   g_watch[160];
size_t g_watchN = 0;
bool   g_watchHit = false;
void watch_text(const char* s, int len) {
    if (g_watchHit || !s || len <= 0) return;
    for (int i = 0; i < len; ++i) {
        if (g_watchN + 1 >= sizeof g_watch) {          // keep the tail only
            const size_t drop = g_watchN + 1 - sizeof g_watch;
            std::memmove(g_watch, g_watch + drop, g_watchN - drop);
            g_watchN -= drop;
        }
        g_watch[g_watchN++] = s[i];
    }
    g_watch[g_watchN] = 0;
    if (std::strstr(g_watch, kWatched)) {
        g_watchHit = true;
        g_watchN = 0;
        g_watch[0] = 0;
        if (d2vita_osd_hide_on_text) d2vita_osd_hide_on_text();
        wx86_vita_progress_c("texte: ligne de copyright vue -> journal a l'ecran efface");
    }
}

// ---- native-font glyph cache -----------------------------------------------
// One 32x24 coverage bitmap per printable ASCII character. D2_PVF=0 in env.txt
// goes back to the 8x16 bitmap font.
// One character the font cannot give (a glyph it does not hold, a width the
// buffer cannot take, a one-pixel "dotted" bitmap) used to switch the WHOLE
// font off. Now only that character falls back to the bitmap glyph, and the
// font is abandoned after 12 such characters -- a font that gives nothing must
// not cost every label.
struct PvfGlyph { int w, h, dx, dy; bool on; uint8_t cov[32 * 24]; };

// Ink polarity, decided once on 'H'. scePvf hands back 255 for ink; a
// different rasteriser (or a wrong pixel format) can hand back the inverse,
// and then every cell is a solid block or nothing at all. Both look like "the
// text is gone", and neither falls back on its own, so the first glyph says
// which case this console is in.
int g_pvfInk = 0;                    // 0 untested, 1 normal, 2 inverted
int g_pvfBad = 0;                    // characters drawn with the 8x16 font

bool pvf_ink_test() {
    PvfGlyph probe;
    int w = 0, h = 0, dx = 0, dy = 0;
    if (!d2v_pvf_glyph('H', 8, 16, probe.cov, 32, &w, &h, &dx, &dy) || w <= 0 || h <= 0) {
        wx86_vita_progress_c("texte: police Vita muette sur 'H' -> police 8x16 gardee");
        return false;
    }
    int inked = 0;
    const int area = w * h;
    for (int gy = 0; gy < h; ++gy)
        for (int gx = 0; gx < w; ++gx)
            if (probe.cov[(size_t)gy * 32u + (size_t)gx] > 0x40) ++inked;
    if (!inked) {
        wx86_vita_progress_c("texte: police Vita sans encre -> police 8x16 gardee");
        return false;
    }
    // Only a glyph with enough pixels can prove polarity: a clipped 1-px
    // bitmap is "all ink", and reading that as inverted blanks every cell.
    g_pvfInk = (area >= 6 && inked * 10 > area * 7) ? 2 : 1;   // >70% = inverted
    char m[112];
    std::snprintf(m, sizeof m, "texte: encre police Vita = %s (%d/%d px, H %dx%d)",
                  g_pvfInk == 2 ? "inversee" : "normale", inked, area, w, h);
    wx86_vita_progress_c(m);
    return true;
}

// Table slot: printable ASCII, then the two marks of the game's copyright
// lines: 0xA9 (c) and 0xAE (R). The old range test dropped them and the 8x16
// keyboard font drew '?' for both (19:50 screenshots).
int pvf_slot(unsigned char ch) {
    if (ch >= 32 && ch < 127) return ch - 32;
    if (ch == 0xA9) return 96;
    if (ch == 0xAE) return 97;
    return -1;
}

PvfGlyph* pvf_glyph(unsigned char ch) {
    static PvfGlyph tab[98];
    static int v = -1;
    static bool off = false;
    if (v < 0) { const char* e = std::getenv("D2_PVF"); v = (e && std::atoi(e) == 0) ? 0 : 1; }
    const int slot = pvf_slot(ch);
    if (!v || off || !d2v_pvf_glyph || slot < 0) return nullptr;
    if (g_pvfInk == 0 && !pvf_ink_test()) { off = true; return nullptr; }
    PvfGlyph& e = tab[slot];
    if (!e.on) {
        int w = 0, h = 0, dx = 0, dy = 0;
        if (!d2v_pvf_glyph((int)ch, 8, 16, e.cov, 32, &w, &h, &dx, &dy) ||
            w < 1 || h < 1 || w > 32 || h > 24) {
            // A NARROW glyph is not a broken font. At the 5x11 cell of the
            // 2026-12-15 17:10 run, '.', ',', '-' and 'i' come back one pixel
            // wide or one pixel tall, and the old "12 characters" rule then
            // dropped the WHOLE font on the main menu -- the player saw no
            // text, then the blocky 8x16 one. Only a font that gives nothing
            // at all is abandoned now (96 refusals; the 'H' ink test already
            // catches a dead font), and the first refusals are named so the
            // next log says which characters this console cannot draw.
            if (++g_pvfBad <= 8) {
                char m[96];
                std::snprintf(m, sizeof m,
                              "texte: police Vita sans image pour 0x%02x (w=%d h=%d)",
                              (unsigned)ch, w, h);
                wx86_vita_progress_c(m);
            }
            if (g_pvfBad >= 96) {
                off = true;
                wx86_vita_progress_c("texte: police Vita abandonnee (96 caracteres sans image) -> 8x16");
            }
            return nullptr;                            // this character only
        }
        e.w = w; e.h = h; e.dx = dx; e.dy = dy; e.on = true;
        static bool said = false;
        if (!said) { said = true; wx86_vita_progress_c("texte: police Vita (scePvf) active"); }
    }
    return &e;
}

// The proportional font on/off switch. Read once.
//
// DEFAULT IS OFF (fixed 8x16). The 2026-12-14 21:36 run used the serif table
// and the player reported that the text looked like another language: the table
// is Times New Roman at 13 px, and at that height every stem is one pixel, so
// the letter shapes do not survive the scale to the Vita panel. Readable beats
// pretty, so the fixed font is back until a thicker table exists.
// `D2_GDIFONT=serif` turns the proportional table on again, for an A/B on the
// same build.
bool gdi_serif_on() {
    static const int v = []{ const char* e = std::getenv("D2_GDIFONT");
                             if (!e || !*e) return 0;                  // default: 8x16
                             return (e[0] == 's' || e[0] == 'S' || e[0] == 'p' || e[0] == 'P') ? 1 : 0; }();
    return v != 0;
}

// One proportional glyph, 16 rows of 16 bits (bit 15 = leftmost column).
// Returns the number of ink pixels written.
int put_bits(uint8_t* px, int w, int h, int pitch, int bpp, uint8_t idx, uint32_t rgb,
             int x0, int y0, const D2GdiGlyph& g) {
    int n = 0;
    for (int gy = 0; gy < 16; ++gy) {
        const uint16_t bits = g.row[gy];
        if (!bits) continue;
        const int py = y0 + gy;
        if (py < 0 || py >= h) continue;
        for (int gx = 0; gx < 16; ++gx) {
            if (!(bits & (0x8000u >> gx))) continue;
            const int pxx = x0 + gx;
            if (pxx < 0 || pxx >= w) continue;
            uint8_t* d = px + (size_t)py * (size_t)pitch + (size_t)pxx * (size_t)(bpp / 8);
            if (bpp == 8) *d = idx;
            else if (bpp == 32) {
                d[0] = (uint8_t)(rgb & 0xFF); d[1] = (uint8_t)((rgb >> 8) & 0xFF);
                d[2] = (uint8_t)((rgb >> 16) & 0xFF); d[3] = 0;
            } else if (bpp == 16) {
                const uint16_t v = (uint16_t)((((rgb >> 19) & 0x1F) << 11) |
                                              (((rgb >> 10) & 0x3F) << 5) |
                                              ((rgb >> 3) & 0x1F));
                d[0] = (uint8_t)(v & 0xFF); d[1] = (uint8_t)(v >> 8);
            }
            ++n;
        }
    }
    return n;
}

// The second complete table the screen can switch to (ddraw_emul.cpp). Weak: a
// host build without the DirectDraw module keeps the one-table behaviour.
extern "C" int ddraw_text_alt_pal(uint8_t* out) __attribute__((weak));
// Reports the index the drawer chose, so the presenter can say what that index
// LOOKS like in the table the frame is shown with (ddraw_emul.cpp).
extern "C" void ddraw_text_note(int idx, uint32_t colorref) __attribute__((weak));
// (The colour-map trace below uses wx86_vita_progress_c, already pulled in
//  through gdi_text.cpp's progress header.)

struct Cache { bool on; uint32_t sum, alt, ref; int idx; };
Cache g_cache[24];
int   g_logs = 0, g_miss = 0;
uint32_t g_runs = 0;                 // TextOutA runs drawn, for the ink bill
unsigned long long g_px = 0;

uint32_t pal_sum(const uint8_t* p) {
    uint32_t s = 2166136261u;
    for (int i = 0; i < 1024; i += 4) {
        s = (s ^ p[i]) * 16777619u;
        s = (s ^ p[i + 1]) * 16777619u;
        s = (s ^ p[i + 2]) * 16777619u;
    }
    return s;
}

// Squared distance between the wanted colour and one entry of a B,G,R,0 table.
int dist2(const uint8_t* t, int e, int r, int g, int b) {
    const uint8_t* q = t + e * 4;
    const int dr = r - (int)q[2], dg = g - (int)q[1], db = b - (int)q[0];
    return dr * dr + dg * dg + db * db;
}

// D2_PAL2=0 maps with one table again.
bool pal2_on() {
    static const int v = []{ const char* e = std::getenv("D2_PAL2");
                             return !(e && e[0] == '0' && e[1] == 0); }();
    return v != 0;
}

// Nearest palette entry for a COLORREF, cached: a menu draws the same few
// colours every frame, and a full 256-entry scan per pixel would be far too
// slow on the Vita.
//
// TWO TABLES. The guest owns two complete 256-entry tables and the screen
// alternates between them, and each puts WHITE at a different index (2026-12-15
// log: `texte: blanc -> idx=15 (ffffff) table=254/256` then `idx=255
// (ffffff) table=255/256`). GDI text is painted ONCE into a surface and stays
// there, so an index that is white in the table of that moment became MAGENTA
// when the other table came back -- the tooltip the player photographed. The
// index must therefore look like the wanted colour in BOTH tables, so the
// search minimises the WORSE of the two distances. idx 255 is ffffff in both
// tables and wins for white; idx 15 is white in one only and loses.
int nearest(const uint8_t* pal, uint32_t sum, uint32_t ref,
            const uint8_t* alt, uint32_t altSum) {
    for (int i = 0; i < 24; ++i)
        if (g_cache[i].on && g_cache[i].sum == sum && g_cache[i].ref == ref &&
            g_cache[i].alt == altSum) return g_cache[i].idx;
    const int r = (int)(ref & 0xFF), g = (int)((ref >> 8) & 0xFF), b = (int)((ref >> 16) & 0xFF);
    int best = 0, bestd = -1;
    for (int e = 0; e < 256; ++e) {
        int d = dist2(pal, e, r, g, b);
        if (alt) { const int d2 = dist2(alt, e, r, g, b); if (d2 > d) d = d2; }
        if (bestd < 0 || d < bestd) { bestd = d; best = e; if (!d) break; }
    }
    if (bestd < 0) bestd = 0;
    // Pure white and pure black take the table's EXTREME when the table has
    // no close entry. A partial table (mostly zero entries) has no white at
    // all, and its "closest to white" entry was magenta on one frame and navy
    // on the next -- the 2026-12-15 12:12 tooltip. The brightest entry is what
    // a player reads as white, the darkest as black.
    const uint32_t want = ref & 0xFFFFFFu;
    if ((want == 0xFFFFFFu || want == 0u) && bestd > 3 * 48 * 48) {
        const bool white = (want == 0xFFFFFFu);
        int bi = best; long bl = -1;
        for (int e = 0; e < 256; ++e) {
            const uint8_t* q = pal + e * 4;
            const long lum = 299l * (long)q[2] + 587l * (long)q[1] + 114l * (long)q[0];
            if (white ? (lum > bl) : (bl < 0 || lum < bl)) { bl = lum; bi = e; }
        }
        best = bi;
    }
    for (int i = 0; i < 24; ++i)
        if (!g_cache[i].on) { g_cache[i].on = true; g_cache[i].sum = sum;
                              g_cache[i].alt = altSum;
                              g_cache[i].ref = ref; g_cache[i].idx = best; break; }
    return best;
}

// ---- GDI text ----------------------------------------------------------------
// A glyph of the Vita font, drawn with a 2x2 ordered matrix: an 8-bit menu
// frame has one ink index only, so coverage becomes on/off dots and the eye
// sees four grey levels without a ramp.
int put_cov(uint8_t* px, int w, int h, int pitch, int bpp, uint8_t idx, uint32_t rgb,
            int x0, int y0, const PvfGlyph& g) {
    static const uint8_t kthr[4] = { 0x80, 0xC0, 0x40, 0x00 };   // (y&1)*2+(x&1)
    const bool inv = (g_pvfInk == 2);
    // A SMALL cell has thin, antialiased stems. The 8x16 request rasterises to
    // about 6x12 (the 8x14 one gave 5x11: the 2026-12-15 17:10 log has
    // "encre police Vita = normale (15/66 px, H 6x11)"), and the 2x2 matrix
    // asked 0x80/0xC0 of two pixels in four, so most of a stem was dropped and
    // the menu read as EMPTY. Up to 16 rows the glyph is drawn solid at the ink
    // test's own threshold; the matrix stays for a larger cell, where it still
    // buys four grey levels.
    const bool small = (g.h <= 16);
    // When the rasteriser emboldens the font itself (scePvfSetEmboldenRate,
    // D2_PVF_BOLD), the right-pixel rule is off: it would add a third pixel to
    // an already 2 px stem and touch the next character.
    static const bool fontBold = (d2v_pvf_bold_rate && d2v_pvf_bold_rate() != 0.f);
    int n = 0;
    for (int gy = 0; gy < g.h; ++gy) {
        const int py = y0 + g.dy + gy;
        if (py < 0 || py >= h) continue;
        const uint8_t* row = g.cov + (size_t)gy * 32u;
        for (int gx = 0; gx < g.w; ++gx) {
            const int pxx = x0 + g.dx + gx;
            // Keep the ink inside the character's own 8 px cell.
            if (pxx < x0 || pxx < 0 || pxx >= w || pxx >= x0 + 8) continue;
            const uint8_t cov = inv ? (uint8_t)(255u - row[gx]) : row[gx];
            // BOLD: a stem that is nearly solid also inks the pixel to its
            // right, so a 1 px stem reads as 2 px once the 640x480 frame is
            // stretched 1.5x to the panel. Only a pixel of 0xC0 or more
            // extends, so the antialiased edges do not smear; the extra pixel
            // stays inside the glyph box, hence inside the 8 px cell.
            if (cov <= (small ? (uint8_t)0x40 : kthr[((py & 1) << 1) | (pxx & 1)])) {
                if (fontBold || !small || gx == 0) continue;
                const uint8_t left = inv ? (uint8_t)(255u - row[gx - 1]) : row[gx - 1];
                if (left <= 0xC0) continue;
            }
            uint8_t* d = px + (size_t)py * (size_t)pitch + (size_t)pxx * (size_t)(bpp / 8);
            if (bpp == 8) *d = idx;
            else if (bpp == 32) {
                d[0] = (uint8_t)(rgb & 0xFF); d[1] = (uint8_t)((rgb >> 8) & 0xFF);
                d[2] = (uint8_t)((rgb >> 16) & 0xFF); d[3] = 0;
            } else if (bpp == 16) {
                const uint16_t v = (uint16_t)((((rgb >> 19) & 0x1F) << 11) |
                                              (((rgb >> 10) & 0x3F) << 5) |
                                              ((rgb >> 3) & 0x1F));
                d[0] = (uint8_t)(v & 0xFF); d[1] = (uint8_t)(v >> 8);
            }
            ++n;
        }
    }
    return n;
}

} // namespace

// ---- SetTextAlign state -----------------------------------------------------
// EMPIRES2.EXE imports SetTextAlign and calls it on the surface DC before
// TextOutA (guest 0x005a6c26: TA_RIGHT, then TextOutA at the right edge of a
// label; 0x005a6d4c: a computed flag). Windows keeps the alignment per DC and
// TextOutA applies it to the anchor point. The table below holds it; the
// TextOutA shim (tools/rt_boot.cpp) reads it back and shifts x/y. Default 0 =
// TA_LEFT|TA_TOP, which is what every DC had before this existed.
struct DcAlign { uint32_t hdc, flags; };
static DcAlign g_dcAlign[16];
static int g_dcAlignN = 0;
extern "C" uint32_t d2_gdi_text_align_get(uint32_t hdc) {
    for (int i = 0; i < g_dcAlignN; ++i)
        if (g_dcAlign[i].hdc == hdc) return g_dcAlign[i].flags;
    return 0u;
}
// SetTextAlign: returns the PREVIOUS alignment (Windows contract).
extern "C" uint32_t d2_gdi_text_align(uint32_t hdc, uint32_t flags) {
    const uint32_t old = d2_gdi_text_align_get(hdc);
    for (int i = 0; i < g_dcAlignN; ++i)
        if (g_dcAlign[i].hdc == hdc) { g_dcAlign[i].flags = flags; return old; }
    if (g_dcAlignN < 16) { g_dcAlign[g_dcAlignN].hdc = hdc;
                           g_dcAlign[g_dcAlignN].flags = flags; ++g_dcAlignN; }
    return old;
}

// The advance the guest must see for one character. Weak-linked from the engine
// (third_party/winx86 win32_shims_gdi32.cpp text_extent): GetTextExtentPoint32A
// answers with the SUM of these, so the guest's own word-wrap and centring use
// exactly the widths this drawer uses. 0 = "no proportional table", and the
// engine keeps its fixed cell.
extern "C" uint32_t d2vita_char_w(unsigned ch) {
    if (!gdi_serif_on()) return 0u;
    if (ch >= 32u && ch < 127u) return g_gdi95[ch - 32u].adv;
    return (ch == 0u) ? 0u : 4u;      // a character this table has no glyph for
}

extern "C" int d2_gdi_text_out(uint32_t hdc, int x, int y, const char* s, int len,
                               uint32_t colorref) {

    // Before anything can fail: the trigger is about the GUEST's text, not
    // about whether this port could rasterise it.
    watch_text(s, len);
    if (!ddraw_dc_target || !s || len <= 0) return 0;
    int w = 0, h = 0, pitch = 0, bpp = 0;
    static uint8_t pal[1024];
    uint8_t* px = ddraw_dc_target(hdc, &w, &h, &pitch, &bpp, pal);
    if (!px || w <= 0 || h <= 0) {
        if (g_miss < 3) { ++g_miss; char m[112];
            std::snprintf(m, sizeof m,
                          "texte: hdc=0x%08x ne correspond a aucune surface (rien dessine)", hdc);
            wx86_vita_progress_c(m); }
        return 0;
    }
    bool havePal = false;
    for (int i = 0; i < 1024; i += 4)
        if (pal[i] || pal[i + 1] || pal[i + 2]) { havePal = true; break; }
    const uint32_t sum = havePal ? pal_sum(pal) : 0u;
    // The OTHER complete table the display can switch to, so the index is right
    // whichever one is on screen when the guest blits this surface.
    static uint8_t alt[1024];
    const uint8_t* ap = nullptr; uint32_t asum = 0;
    if (bpp == 8 && pal2_on() && ddraw_text_alt_pal && ddraw_text_alt_pal(alt)) {
        int nz2 = 0;
        for (int i = 0; i < 1024; i += 4)
            if (alt[i] || alt[i + 1] || alt[i + 2]) ++nz2;
        if (nz2 >= 192) { ap = alt; asum = pal_sum(alt); }
    }
    int idx = -1;
    if (bpp == 8) { if (!havePal) return 0; idx = nearest(pal, sum, colorref, ap, asum);
                    if (ddraw_text_note) ddraw_text_note(idx, colorref);
                    // Colour map trace (bounded 16): the requested COLORREF, the
                    // entry chosen and what that entry is in both tables.
                    { static uint32_t seen[16]; static int nseen = 0; uint32_t key = colorref ^ ((uint32_t)idx << 24);
                      bool dup = false; for (int i = 0; i < nseen; ++i) if (seen[i] == key) { dup = true; break; }
                      if (!dup && nseen < 16) { seen[nseen++] = key; const uint8_t* q = pal + (size_t)idx * 4;
                          const uint8_t* q2 = ap ? ap + (size_t)idx * 4 : q; char m[176];
                          std::snprintf(m, sizeof m, "texte: couleur=%06x -> idx=%d A=%02x%02x%02x B=%02x%02x%02x hdc=%08x",
                                        colorref & 0xFFFFFFu, idx, q[2], q[1], q[0], q2[2], q2[1], q2[0], hdc);
                          wx86_vita_progress_c(m); } } }
    // COLORREF is 0x00BBGGRR; the DIB wants 0x00RRGGBB in memory as B,G,R,0.
    const uint32_t rgb = ((colorref & 0xFFu) << 16) | (colorref & 0xFF00u) | ((colorref >> 16) & 0xFFu);
    // How a pure WHITE request was answered, for the first 12 of them. The
    // tooltip is the first white text of an in-game run, so this line names
    // the table and the entry the tooltip got: `idx` with its colour and the
    // number of valid entries in the table (a partial table cannot give white).
    if (bpp == 8 && (colorref & 0xFFFFFFu) == 0xFFFFFFu) {
        static int nw = 0;
        if (nw < 12) { ++nw;
            const uint8_t* q = pal + (size_t)(idx < 0 ? 0 : idx) * 4;
            int nz = 0;
            for (int e = 0; e < 256; ++e)
                if (pal[e * 4] || pal[e * 4 + 1] || pal[e * 4 + 2]) ++nz;
            char m[192];
            if (ap) {
                const uint8_t* q2 = ap + (size_t)(idx < 0 ? 0 : idx) * 4;
                std::snprintf(m, sizeof m,
                    "texte: blanc -> idx=%d A=%02x%02x%02x table=%d/256 B=%02x%02x%02x",
                    idx, q[2], q[1], q[0], nz, q2[2], q2[1], q2[0]);
            } else {
                std::snprintf(m, sizeof m,
                    "texte: blanc -> idx=%d A=%02x%02x%02x table=%d/256 B=aucune",
                    idx, q[2], q[1], q[0], nz);
            }
            wx86_vita_progress_c(m); }
    }
    const bool serif = gdi_serif_on();
    int drawn = 0, cx = x;
    for (int i = 0; i < len; ++i) {
        // Proportional serif first (the PC's look), then the Vita's own font,
        // then the 8x16 bitmap.
        if (serif) {
            const unsigned char sc = (unsigned char)s[i];
            if (sc >= 32 && sc < 127) {
                const D2GdiGlyph& gl = g_gdi95[sc - 32];
                drawn += put_bits(px, w, h, pitch, bpp, (uint8_t)(idx < 0 ? 0 : idx), rgb,
                                  cx, y, gl);
                cx += (int)gl.adv;
                continue;
            }
        }
        // The Vita's own font when it is there; the 8x16 bitmap otherwise.
        const PvfGlyph* pg = pvf_glyph((unsigned char)s[i]);
        if (pg) {
            drawn += put_cov(px, w, h, pitch, bpp, (uint8_t)(idx < 0 ? 0 : idx), rgb,
                             cx, y, *pg);
            cx += 8;
            continue;
        }
        const unsigned char* g = d2kb::glyph(s[i]);
        if (g) {
            for (int gy = 0; gy < 16; ++gy) {
                const int py = y + gy;
                if (py < 0 || py >= h) continue;
                for (int gx = 0; gx < 8; ++gx) {
                    if (!(g[gy] & (0x80 >> gx))) continue;
                    const int pxx = cx + gx;
                    if (pxx < 0 || pxx >= w) continue;
                    uint8_t* d = px + (size_t)py * (size_t)pitch + (size_t)pxx * (size_t)(bpp / 8);
                    if (bpp == 8) *d = (uint8_t)idx;
                    else if (bpp == 32) {
                        d[0] = (uint8_t)(rgb & 0xFF); d[1] = (uint8_t)((rgb >> 8) & 0xFF);
                        d[2] = (uint8_t)((rgb >> 16) & 0xFF); d[3] = 0;
                    } else if (bpp == 16) {
                        const uint16_t v = (uint16_t)((((rgb >> 19) & 0x1F) << 11) |
                                                      (((rgb >> 10) & 0x3F) << 5) |
                                                      ((rgb >> 3) & 0x1F));
                        d[0] = (uint8_t)(v & 0xFF); d[1] = (uint8_t)(v >> 8);
                    }
                    ++drawn;
                }
            }
        }
        cx += 8;
    }
    g_px += (unsigned long long)drawn;
    // Three bounded lines say whether the port drew ANY text ink in this run.
    // "px=0" with the guest still asking for text means this port dropped it;
    // "px" large and still no text on screen means the guest cleared or
    // blitted over it, and the next suspect is the fill path (D2_GDIFILL=0).
    ++g_runs;
    if (g_runs == 1u || g_runs == 100u || g_runs == 1000u) {
        char m[128];
        std::snprintf(m, sizeof m, "texte: bilan %u appels, %llu px d'encre, encre=%s",
                      g_runs, (unsigned long long)g_px,
                      g_pvfInk == 2 ? "inversee" : g_pvfInk == 1 ? "normale" : "8x16");
        wx86_vita_progress_c(m);
    }
    if (drawn && ddraw_gdi_painted) ddraw_gdi_painted(hdc);
    if (g_logs < 6 && drawn) {
        ++g_logs; char m[176];
        std::snprintf(m, sizeof m,
                      "texte: dessin hdc=0x%08x %dx%d %dbpp idx=%d px=%d '%c%c%c'",
                      hdc, w, h, bpp, idx, drawn,
                      s[0] ? s[0] : ' ', len > 1 ? s[1] : ' ', len > 2 ? s[2] : ' ');
        wx86_vita_progress_c(m);
    }
    return drawn;
}

// ---- GDI blits --------------------------------------------------------------
// BitBlt used to be answered by presenting the frame, so the guest's own pixel
// copies were dropped. EMPIRES paints its in-game pointer from INTERFAC.DRS
// with mask blits (SRCAND then SRCPAINT) on a surface's DC (Ghidra:
// FUN_004e9800), which is why the screen only ever showed this port's arrow.
// This copies pixels between two DC-mapped guest surfaces for the ROPs a 1997
// title uses. It returns 0 -- caller presents as before -- whenever the two DCs
// are not both mapped surfaces or their depths differ.
extern "C" int d2_gdi_bitblt(uint32_t hdcDst, int x, int y, int w, int h,
                             uint32_t hdcSrc, int x0, int y0, uint32_t rop) {
    if (!ddraw_dc_target || w <= 0 || h <= 0) return 0;
    static uint8_t dpal[1024], spal[1024];
    int dw = 0, dh = 0, dpitch = 0, dbpp = 0;
    uint8_t* dst = ddraw_dc_target(hdcDst, &dw, &dh, &dpitch, &dbpp, dpal);
    if (!dst || dw <= 0 || dh <= 0) return 0;
    const bool plain = (rop == 0x00000042u || rop == 0x00FF0062u);   // no source needed
    int sw = 0, sh = 0, spitch = 0, sbpp = 0;
    uint8_t* src = nullptr;
    if (!plain) {
        src = ddraw_dc_target(hdcSrc, &sw, &sh, &spitch, &sbpp, spal);
        if (!src || sbpp != dbpp || sw <= 0 || sh <= 0) {
            static int mine = 0;
            if (mine < 3) { ++mine; char m[160];
                std::snprintf(m, sizeof m,
                    "gdi: BitBlt 0x%08x->0x%08x %dx%d rop=0x%08x source non exploitable (present seul)",
                    hdcSrc, hdcDst, w, h, rop);
                wx86_vita_progress_c(m); }
            return 0;
        }
    }
    const int b = dbpp / 8;
    if (b != 1 && b != 2 && b != 4) return 0;
    // Clip to both surfaces: a 1997 title blits partly off-screen.
    if (x < 0) { w += x; x0 -= x; x = 0; }
    if (y < 0) { h += y; y0 -= y; y = 0; }
    if (x + w > dw) w = dw - x;
    if (y + h > dh) h = dh - y;
    if (src) {
        if (x0 < 0) { w += x0; x -= x0; x0 = 0; }
        if (y0 < 0) { h += y0; y -= y0; y0 = 0; }
        if (x0 + w > sw) w = sw - x0;
        if (y0 + h > sh) h = sh - y0;
    }
    if (w <= 0 || h <= 0) return 0;
    int rows = 0;
    for (int r = 0; r < h; ++r) {
        uint8_t* d = dst + (size_t)(y + r) * (size_t)dpitch + (size_t)x * (size_t)b;
        const uint8_t* s = src ? src + (size_t)(y0 + r) * (size_t)spitch + (size_t)x0 * (size_t)b
                               : nullptr;
        const int n = w * b;
        switch (rop) {
        case 0x00CC0020u: if (s) std::memcpy(d, s, (size_t)n); break;   // SRCCOPY
        case 0x00000042u: std::memset(d, 0, (size_t)n); break;          // BLACKNESS
        case 0x00FF0062u: std::memset(d, 0xFF, (size_t)n); break;       // WHITENESS
        case 0x00330008u: for (int i = 0; i < n; ++i) d[i] = (uint8_t)~s[i]; break;  // NOTSRCCOPY
        case 0x008800C6u: for (int i = 0; i < n; ++i) d[i] &= s[i]; break;           // SRCAND
        case 0x00EE0086u: for (int i = 0; i < n; ++i) d[i] |= s[i]; break;           // SRCPAINT
        case 0x00660046u: for (int i = 0; i < n; ++i) d[i] ^= s[i]; break;           // SRCINVERT
        default: {
            static int unk = 0;
            if (unk < 3) { ++unk; char m[128];
                std::snprintf(m, sizeof m, "gdi: BitBlt rop=0x%08x inconnu (present seul)", rop);
                wx86_vita_progress_c(m); }
            return 0; }
        }
        ++rows;
    }
    if (ddraw_gdi_painted) ddraw_gdi_painted(hdcDst);
    static int logged = 0;
    if (logged < 8 && w <= 64 && h <= 64) {          // a pointer-sized sprite
        ++logged; char m[144];
        std::snprintf(m, sizeof m, "gdi: BitBlt %dx%d rop=0x%08x (%d lignes copiees)",
                      w, h, rop, rows);
        wx86_vita_progress_c(m);
    }
    return rows;
}

// ---- GDI fills ---------------------------------------------------------------
// USER32!FillRect and GDI PatBlt used to answer TRUE and paint nothing, so any
// rectangle the guest fills itself stayed invisible. The campaign list's
// selected row is drawn that way, which is why no other campaign showed a
// highlight. This fills on the surface that owns the DC, in the brush colour.
// Returns the rows filled; 0 = unknown DC or unknown colour, nothing drawn.
// No present here: the guest blits its own drawing to the screen afterwards.
// D2_GDIFILL=0 in env.txt paints nothing again, i.e. the answer before section
// 18.2. One line in env.txt then tells "the new fills covered the labels" from
// "the text path drew nothing" on the same build, without a rebuild.
static bool fill_on() {
    static int v = -1;
    if (v < 0) {
        const char* e = std::getenv("D2_GDIFILL");
        v = (e && std::atoi(e) == 0) ? 0 : 1;
        if (!v) wx86_vita_progress_c("gdi: remplissages DESACTIVES (D2_GDIFILL=0)");
    }
    return v != 0;
}

extern "C" int d2_gdi_fill(uint32_t hdc, int x, int y, int w, int h,
                           uint32_t colorref, int haveColor) {
    if (!fill_on() || !ddraw_dc_target || !haveColor || w <= 0 || h <= 0) return 0;
    int dw = 0, dh = 0, pitch = 0, bpp = 0;
    static uint8_t pal[1024];
    uint8_t* px = ddraw_dc_target(hdc, &dw, &dh, &pitch, &bpp, pal);
    if (!px || dw <= 0 || dh <= 0) return 0;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > dw) w = dw - x;
    if (y + h > dh) h = dh - y;
    if (w <= 0 || h <= 0) return 0;
    const int b = bpp / 8;
    if (b != 1 && b != 2 && b != 4) return 0;
    int idx = -1;
    if (bpp == 8) {
        bool havePal = false;
        for (int i = 0; i < 1024; i += 4)
            if (pal[i] || pal[i + 1] || pal[i + 2]) { havePal = true; break; }
        if (!havePal) return 0;
        idx = nearest(pal, pal_sum(pal), colorref, nullptr, 0u);
    }
    const uint32_t rgb = ((colorref & 0xFFu) << 16) | (colorref & 0xFF00u) | ((colorref >> 16) & 0xFFu);
    const uint16_t v16 = (uint16_t)((((rgb >> 19) & 0x1F) << 11) |
                                    (((rgb >> 10) & 0x3F) << 5) | ((rgb >> 3) & 0x1F));
    const int n = w * b;
    for (int r = 0; r < h; ++r) {
        uint8_t* d = px + (size_t)(y + r) * (size_t)pitch + (size_t)x * (size_t)b;
        if (b == 1) std::memset(d, (uint8_t)idx, (size_t)n);
        else if (b == 4) {
            for (int i = 0; i < n; i += 4) {
                d[i] = (uint8_t)(rgb & 0xFF); d[i + 1] = (uint8_t)((rgb >> 8) & 0xFF);
                d[i + 2] = (uint8_t)((rgb >> 16) & 0xFF); d[i + 3] = 0;
            }
        } else {
            for (int i = 0; i < n; i += 2) {
                d[i] = (uint8_t)(v16 & 0xFF); d[i + 1] = (uint8_t)(v16 >> 8);
            }
        }
    }
    static int logged = 0;
    if (logged < 6) { ++logged; char m[176];
        std::snprintf(m, sizeof m, "gdi: remplissage hdc=0x%08x %d,%d %dx%d %dbpp idx=%d",
                      hdc, x, y, w, h, bpp, idx);
        wx86_vita_progress_c(m); }
    return h;
}
