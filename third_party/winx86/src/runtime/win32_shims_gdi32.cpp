// src/runtime/win32_shims_gdi32.cpp — see win32_shims_gdi32.h. Fake handles,
// honest no-ops, and pure functions of their arguments — no game-window
// state, no dependency on any consumer-hosted helper.
//
// Stays consumer-side (not generalized here), each for a concrete reason:
// CreateDIBSection, SetDIBColorTable (own the DIB bits/palette state),
// BitBlt/StretchBlt (the frame-boundary hook driving the per-image
// orchestration, not a generic GDI operation), and TextOutA (needs
// consumer-hosted string/logging helpers). GetDIBColorTable is a pure
// constant stub — unlike its Set counterpart it never touches the palette,
// so it lives here instead.
#include "win32_shims_gdi32.h"
#include "runtime/bridge.h"
#include "runtime/cpu.h"
#include "platform/vita_host.h"   // wx86_vita_progress: the extent probe must reach the log
#include "runtime/host_clock.h"    // wx86_now_us: gap between two extent calls
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>

using namespace d2rt;

namespace {
// Neutral placeholder default — never a real guest's actual resolution.
// wx86_set_screen_size() is expected to be called once at boot by the
// consumer before any shim that reads it actually executes (registration
// order doesn't matter; only first *execution* does, and shims only run
// once the guest is pumping).
uint32_t g_screenW = 640, g_screenH = 480;

// ---- GDI palette state -----------------------------------------------------
// Every GDI palette entry point here used to be a pure no-op: CreatePalette
// returned a fake handle, SetPaletteEntries answered 256 without storing
// anything, SelectPalette/RealizePalette did nothing. On Windows an 8bpp
// application can set the screen table exactly this way, and a guest that does
// would have its menu palette dropped on the floor: the surface would hold a
// perfectly good image and every presented frame would come out black.
//
// A LOGICAL palette owns its own 256 entries, in the presenter's DIB order
// (B,G,R,0) -- the same array ddraw_emul.cpp hands to d2vita_present. One
// shared table for every handle lost a cached palette when another screen
// created one: the Scenario Instructions dialog palette overwrote the in-game
// table, and returning to the cached in-game HPALETTE restored nothing
// (2026-12-16, corrupted colours after OK). SelectPalette now picks a handle
// per DC and RealizePalette copies THAT handle's entries to the display table.
struct GdiPal { uint32_t handle; bool live; uint8_t e[1024]; };
constexpr int kGdiPalMax = 64;
static GdiPal g_gdiPals[kGdiPalMax];
static int    g_gdiPalN = 0;
uint8_t  g_gdiPal[1024];               // display table (last realized palette)
uint32_t g_gdiPalSeen = 0;              // entries written since boot, for the log line
static uint32_t g_gdiActivePal = 0;     // logical palette last realized
static uint32_t g_gdiFirstPal  = 0;     // first palette created (pre-realize base)
static bool     g_gdiAnyRealized = false;
struct DcPal { uint32_t hdc, pal; };
static DcPal g_dcPal[16];
static int   g_dcPalN = 0;
uint32_t g_lastTextColor = 0;  // SetTextColor's last value (0x00BBGGRR)

// SetTextColor is PER DEVICE CONTEXT on Windows. One global made every later
// drawer paint with the last colour anybody selected, whatever DC it belonged
// to: the 2026-12-15 11:10 run shows the in-game tooltip arriving in MAGENTA on
// the tooltip bar's own DC, not in the white the panel text uses. The table
// below remembers the last colour of each DC (24 distinct handles is more than
// EMPIRES uses), and a DC never seen falls back to the global, so nothing that
// worked before changes.
struct DcColour { uint32_t hdc, col; };
static DcColour g_dcCol[24];
static int g_dcColN = 0;
static void note_dc_colour(uint32_t hdc, uint32_t col){
    for (int i = 0; i < g_dcColN; ++i) if (g_dcCol[i].hdc == hdc) { g_dcCol[i].col = col; return; }
    if (g_dcColN < 24) { g_dcCol[g_dcColN].hdc = hdc; g_dcCol[g_dcColN].col = col; ++g_dcColN; }
}
// The public reader lives OUTSIDE this anonymous namespace, next to
// wx86_gdi_text_color(): a definition in here has internal linkage and the
// compiler drops it as unused, which is exactly what the first build of this
// change did (undefined reference at link).

// ddraw_emul.cpp owns the screen table; this hook is what makes a GDI palette
// reach it. WEAK so the library still links for consumers that carry no
// DirectDraw module (lookup is guarded below, address 0 means "absent").
extern "C" void ddraw_note_gdi_palette(const uint8_t*) __attribute__((weak));

GdiPal* gdi_find_pal(uint32_t h){
    if (!h) return nullptr;
    for (int i = 0; i < g_gdiPalN; ++i)
        if (g_gdiPals[i].live && g_gdiPals[i].handle == h) return &g_gdiPals[i];
    return nullptr;
}
GdiPal* gdi_new_pal(){
    int slot = -1;
    for (int i = 0; i < g_gdiPalN; ++i)
        if (!g_gdiPals[i].live) { slot = i; break; }
    if (slot < 0) {
        if (g_gdiPalN >= kGdiPalMax) return nullptr;
        slot = g_gdiPalN++;
    }
    GdiPal& p = g_gdiPals[slot];
    // Own handle range (0x88100000..3f): the old 0x88000100 base overlapped
    // the unbounded font/region/brush/pen counters below, so a DeleteObject on
    // one of those handles freed a live palette (Random Map screen palette
    // 88000100 became "inconnu", GetPaletteEntries fell back to the previous
    // GDI table and the whole random map showed the brown menu palette).
    // Revert: put 0x88000100u back and restore the old bases below.
    p.handle = 0x88100000u + (uint32_t)slot;
    p.live = true;
    std::memset(p.e, 0, sizeof p.e);
    return &p;
}
void gdi_release_pal(uint32_t h){
    GdiPal* p = gdi_find_pal(h);
    if (!p) return;
    p->live = false;
    for (int i = 0; i < g_dcPalN; ++i) if (g_dcPal[i].pal == h) g_dcPal[i].pal = 0;
    if (g_gdiActivePal == h) g_gdiActivePal = 0;
}
void gdi_publish_palette(){
    if (ddraw_note_gdi_palette) ddraw_note_gdi_palette(g_gdiPal);
}
void gdi_set_dc_pal(uint32_t hdc, uint32_t h){
    for (int i = 0; i < g_dcPalN; ++i)
        if (g_dcPal[i].hdc == hdc) { g_dcPal[i].pal = h; return; }
    if (g_dcPalN < 16) { g_dcPal[g_dcPalN].hdc = hdc; g_dcPal[g_dcPalN].pal = h; ++g_dcPalN; }
}
uint32_t gdi_get_dc_pal(uint32_t hdc){
    for (int i = 0; i < g_dcPalN; ++i) if (g_dcPal[i].hdc == hdc) return g_dcPal[i].pal;
    return 0;
}
int gdi_pal_nz(const uint8_t* t){
    int nz = 0;
    for (int e = 0; e < 256; ++e)
        if (t[e*4+0] || t[e*4+1] || t[e*4+2]) ++nz;
    return nz;
}
uint32_t gdi_rgb16(const uint8_t* t){
    return ((uint32_t)t[16*4+2] << 16) | ((uint32_t)t[16*4+1] << 8) | t[16*4+0];
}

uint32_t gdi_read_entries(Cpu& c, const uint8_t* table, uint32_t start, uint32_t n, uint32_t dst, uint32_t hpal = 0, bool known = true){
    if (!table) table = g_gdiPal;
    // TEMP diag (2026-12-15 15:22): the tooltip's text colour is built by the
    // guest from GetPaletteEntries(hpal, index, 1, &entry) (Ghidra FUN_00406890,
    // palette branch), so log the index and the entry this port returns. A
    // constant index with a moving entry = the table moves; a moving index =
    // the guest asks for another entry. Bounded: 40 distinct pairs.
    // Revert: delete this block.
    if (n == 1 && dst) {
        const uint32_t ret = c.read_u32(c.reg(R_ESP));
        const uint32_t i0 = start & 0xffu;
        const uint32_t col = ((uint32_t)table[i0 * 4 + 2] << 16) |
                             ((uint32_t)table[i0 * 4 + 1] << 8) | table[i0 * 4 + 0];
        static uint32_t seen[40]; static int nseen = 0, nlog = 0;
        const uint32_t key = (i0 << 24) ^ col;
        bool dup = false;
        for (int i = 0; i < nseen; ++i) if (seen[i] == key) { dup = true; break; }
        if (!dup && nseen < 40) seen[nseen++] = key;
        if (!dup && nlog < 40) { ++nlog; char m[160];
            std::snprintf(m, sizeof m, "gdi: GetPaletteEntries h=%08x%s idx=%u -> %06x caller=%08x%s",
                          hpal, known ? "" : "(inconnu)", i0, col, ret,
                          nlog == 40 ? " (suite muette)" : "");
            wx86_vita_progress_c(m); }
    }
    // Give back the stored table in the guest's PALETTEENTRY order (R,G,B,flags).
    // A missing writer here is what kept the screen black: AoE calls
    // GetPaletteEntries() to fetch its own palette before installing it, and a
    // stub that returns without writing left the caller's 1 KiB buffer empty.
    if (!dst || !n) return 0;
    uint32_t w = 0;
    for (uint32_t i = 0; i < n && start + i < 256u; ++i) {
        const uint8_t e[4] = { table[(start + i) * 4 + 2], table[(start + i) * 4 + 1],
                               table[(start + i) * 4 + 0], 0 };
        c.write(dst + i * 4, e, 4); ++w;
    }
    return w;
}

uint32_t gdi_store_entries(Cpu& c, uint32_t hpal, uint32_t base, uint32_t n, uint32_t src){
    if (!src || !n) return 0u;
    GdiPal* p = gdi_find_pal(hpal);
    // Unknown handle: keep the old shared-table behaviour for a caller that
    // passes something this shim did not create; never drop the write.
    uint8_t* dst = p ? p->e : g_gdiPal;
    uint32_t w = 0;
    for (uint32_t i = 0; i < n && base + i < 256u; ++i) {
        uint8_t e[4];
        if (!c.read(src + i * 4, e, 4)) break;
        dst[(base + i) * 4 + 0] = e[2];     // B
        dst[(base + i) * 4 + 1] = e[1];     // G
        dst[(base + i) * 4 + 2] = e[0];     // R
        dst[(base + i) * 4 + 3] = 0;
        ++w;
    }
    g_gdiPalSeen += w;
    // TEMP diag (2026-12-15 15:22): who rewrites the GDI table, and when. A
    // tooltip colour taken from this table moves with these calls. Bounded 20.
    { static int nlog = 0; if (nlog < 20) { ++nlog;
        const uint32_t ret = c.read_u32(c.reg(R_ESP)); char m[160];
        std::snprintf(m, sizeof m, "gdi: palette ecrite h=%08x base=%u n=%u caller=%08x%s",
                      hpal, base, n, ret, nlog == 20 ? " (suite muette)" : "");
        wx86_vita_progress_c(m); } }
    // TEMP diag (2026-12-15 16:17): the tooltip's text colour is palette
    // index 0xff (Ghidra FUN_00406890), the panel text uses 0x70 and the
    // warning 0x56. Print those three entries of every 256-entry write, so
    // the next log says whether the palette itself is wrong or the lookup
    // is. Bounded 8. Revert: delete this block.
    if (base == 0 && n >= 256) {
        static int nlog = 0;
        if (nlog < 8) { ++nlog; char m[176];
            std::snprintf(m, sizeof m,
                "gdi: palette h=%08x 56=%02x%02x%02x 70=%02x%02x%02x ff=%02x%02x%02x caller=%08x",
                hpal,
                dst[0x56*4+2], dst[0x56*4+1], dst[0x56*4+0],
                dst[0x70*4+2], dst[0x70*4+1], dst[0x70*4+0],
                dst[0xff*4+2], dst[0xff*4+1], dst[0xff*4+0],
                c.read_u32(c.reg(R_ESP)));
            wx86_vita_progress_c(m); }
    }
    bool shown = false;
    if (p && dst == p->e) {
        // Keep the display table in step while this handle is the display one.
        // CreatePalette sets g_gdiActivePal to every palette it mirrors (§41.50).
        if (hpal == g_gdiActivePal) {
            std::memcpy(g_gdiPal, p->e, sizeof g_gdiPal);
            shown = true;
        }
    } else if (dst == g_gdiPal) {
        shown = true;
    }
    if (w && shown) gdi_publish_palette();
    return w;
}

// ---- brushes: a handle that remembers its colour ---------------------------
// CreateSolidBrush used to return a fresh handle and DROP the colour, and
// PatBlt/FillRect painted nothing. On the AoE campaign screen the selected
// row's highlight is painted with one of those two, so it never appeared. A
// handle is opaque to the guest, so keeping the colour on this side cannot
// change what the guest sees -- only what this port can paint with.
// 24 slots: a 1997 title creates a handful of brushes; a full table falls back
// to the old behaviour (a handle with no colour, so nothing is filled).
// Revert: empty the table (g_nbrushes = 0) and restore the two stub lambdas.
struct GdiBrush { uint32_t h; uint32_t color; uint8_t have; };
GdiBrush g_brushes[24];
int      g_nbrushes = 0;
uint32_t g_nextBrush = 0x88200000u;      // own range: never a palette
uint32_t g_selObj = 0;                   // last SelectObject argument

void add_brush(uint32_t h, uint32_t color, bool have) {
    if (g_nbrushes >= 24) return;
    GdiBrush& b = g_brushes[g_nbrushes++];
    b.h = h; b.color = color & 0x00FFFFFFu; b.have = have ? 1 : 0;
}
uint32_t new_brush(uint32_t color, bool have) {
    const uint32_t h = g_nextBrush++;
    add_brush(h, color, have);
    return h;
}
bool brush_known(uint32_t h) {
    for (int i = 0; i < g_nbrushes; ++i) if (g_brushes[i].h == h) return true;
    return false;
}
int brush_color(uint32_t h, uint32_t* out) {
    for (int i = 0; i < g_nbrushes; ++i) {
        if (g_brushes[i].h != h) continue;
        if (!g_brushes[i].have) return 0;
        if (out) *out = g_brushes[i].color;
        return 1;
    }
    return 0;
}

// ddraw_emul.cpp/gdi_text.cpp side: paint a rect on a DC-mapped guest
// surface. WEAK so a consumer that carries no GDI text unit still links.
extern "C" int d2_gdi_fill(uint32_t hdc, int x, int y, int w, int h,
                           uint32_t colorref, int haveColor) __attribute__((weak));

// ---- text extent probe ------------------------------------------------------
// GetTextExtentPoint32A drives EMPIRES' panel word-wrap (guest FUN_00510880,
// the block at guest 0x03a10a15 = Ghidra 0x00510a15). That loop grows the
// character count while SIZE.cx stays below the panel width, two calls per
// character, so a wrong cx turns one wrap into a full scan of the string and
// the frame takes seconds. The answer is kept as the 8x16 cell this port
// draws with (gdi_text.cpp), but every call is counted and the repeated ones
// are logged with the caller, the count and the string head: that is what
// tells a normal font from a loop that never stops growing.
// Throttle: first 10 calls, then one line per 512. Never inside the hot path
// beyond an increment and a compare.
// Width of one character, in pixels. 8 is the cell this port draws with, and
// it is the only honest answer while no real font metrics exist. D2_EXTENT_W
// changes it for ONE measurement, not for a fix: EMPIRES' wrap asks one
// GetTextExtentPoint32A per character of every line, so the number of calls
// grows with the square of (characters per line). If a wider cell makes the
// in-game text screen appear quickly, the cost is that count and nothing else;
// if it does not, the loop is stuck for another reason. Clamped to 4..32.
// Revert: delete cell_w() and put `8u * n` back.
static uint32_t cell_w(){
    static uint32_t v = 0;
    if (!v) {
        const char* e = std::getenv("D2_EXTENT_W");
        v = (e && *e) ? (uint32_t)std::strtoul(e, nullptr, 10) : 8u;
        if (v < 4u)  v = 4u;
        if (v > 32u) v = 32u;
    }
    return v;
}
// PROPORTIONAL WIDTHS, FROM THE PORT THAT DRAWS THE TEXT.
//
// This unit only knows a fixed cell, which is right while the port draws with a
// fixed-cell font. d2vita's gdi_text.cpp can draw with a proportional table
// (Times New Roman, generated at build time), and then a fixed answer here
// would make the guest wrap and centre for a font that is not on screen. The
// hook is weak and returns 0 when that table is off, so a port that does not
// use one keeps exactly the old behaviour.
extern "C" uint32_t d2vita_char_w(unsigned ch) __attribute__((weak));
static uint32_t g_cw[256];                 // 0 = not asked yet
static bool     g_cwKnown[256];

uint32_t text_extent(Cpu& c, const char* what){
    uint32_t p = c.arg(3);
    uint32_t n = c.arg(2);
    if (n > 0x10000u) n = 0x10000u;          // no guest passes an absurd count
    const uint32_t cw = cell_w();
    uint32_t cx = cw * n, cy = 16u;
    if (d2vita_char_w && n) {
        const uint32_t sp = c.arg(1);
        uint32_t total = 0, off = 0;
        uint8_t buf[64];
        bool all = true;
        while (off < n) {
            uint32_t k = n - off; if (k > sizeof buf) k = (uint32_t)sizeof buf;
            if (!sp || !c.read(sp + off, buf, k)) { all = false; break; }
            for (uint32_t i = 0; i < k; ++i) {
                const unsigned ch = buf[i];
                if (!g_cwKnown[ch]) { g_cwKnown[ch] = true; g_cw[ch] = d2vita_char_w(ch); }
                if (!g_cw[ch]) { all = false; break; }      // table off: keep the cell
                total += g_cw[ch];
            }
            if (!all) break;
            off += k;
        }
        if (all) cx = total;
    }
    if (p) { c.write_u32(p, cx); c.write_u32(p + 4, cy); }
    static uint32_t calls = 0, shown = 0;
    // Gap between two extent calls, averaged. The shim body costs ~0.13 ms
    // (natif line), yet the campaign wrap only asks ~53 extents per second:
    // ~18 ms of wall time per iteration are spent OUTSIDE the shim. This field
    // says so with one number, instead of guessing where the 18 ms go.
    static uint64_t last_us = 0, dt_sum = 0;
    static uint32_t dt_n = 0;
    ++calls;
    { const uint64_t t = wx86_now_us();
      if (last_us && t > last_us) { dt_sum += t - last_us; ++dt_n; }
      last_us = t; }
    if (shown < 10 || (calls & 511u) == 0u) {
        ++shown;
        const uint32_t caller = c.read_u32(c.reg(R_ESP));
        char head[20]; head[0] = 0;
        const uint32_t s = c.arg(1);
        if (s && n) {
            const uint32_t k = n < 16u ? n : 16u;
            char tmp[20];
            if (c.read(s, tmp, k)) {
                tmp[k] = 0;
                size_t o = 0;
                for (uint32_t i = 0; i < k && tmp[i] && o + 1 < sizeof head; ++i) {
                    const unsigned char ch = (unsigned char)tmp[i];
                    head[o++] = (ch >= 0x20 && ch < 0x7f) ? (char)ch : '.';
                }
                head[o] = 0;
            }
        }
        char m[200];
        std::snprintf(m, sizeof m,
            "menu: extent %s n=%u cx=%u cy=%u cw=%u caller=%08x appels=%u dt=%llu us texte='%s'",
            what, n, cx, cy, cw, caller, calls,
            (unsigned long long)(dt_n ? dt_sum / dt_n : 0), head);
        wx86_vita_progress(m);
    }
    return 1u;
}
}

void wx86_set_screen_size(uint32_t w, uint32_t h){ g_screenW = w; g_screenH = h; }
uint32_t wx86_gdi_text_color(){ return g_lastTextColor; }
// The colour THIS device context last selected, or the global when the guest
// never coloured it. Windows keeps SetTextColor per DC; see the table above.
uint32_t wx86_gdi_text_color_dc(uint32_t hdc){
    for (int i = 0; i < g_dcColN; ++i) if (g_dcCol[i].hdc == hdc) return g_dcCol[i].col;
    return g_lastTextColor;
}
uint32_t wx86_screen_w(){ return g_screenW; }
uint32_t wx86_screen_h(){ return g_screenH; }

// Brush handle -> COLORREF. 1 = the colour is known (a solid brush this unit
// created), 0 = unknown or a hollow brush, so the caller paints nothing.
// Used by the USER32 FillRect shim (src/runtime/win32_shims_aoe.cpp).
extern "C" int wx86_gdi_brush_color(uint32_t h, uint32_t* out){
    return brush_color(h, out);
}

void win32_shims_gdi32_install(Bridge& br){
    auto GD=[&](const char* name,uint32_t ac,std::function<uint32_t(Cpu&)> fn){
        Shim s; s.argc=ac; s.stdcall_cleanup=true; s.tag=std::string("GDI32.dll!")+name;
        s.fn=std::move(fn);
        br.register_shim("GDI32.dll",name,s);
    };
    GD("GetStockObject",1,[](Cpu&c){
        // Only the stock BRUSHES carry a colour this port can paint with:
        // WHITE_BRUSH 0 .. BLACK_BRUSH 4 and NULL/HOLLOW_BRUSH 5, each on its
        // own handle. Every other id (pens 6..12, DEFAULT_GUI_FONT 17, ...)
        // keeps the old placeholder handle -- D2 and AoE both pass those to
        // SelectObject and only ever test the result for non-zero.
        static const uint32_t kCol[6] = { 0xFFFFFFu, 0xC0C0C0u, 0x808080u,
                                          0x404040u, 0x000000u, 0x000000u };
        const uint32_t id = c.arg(0);
        if (id <= 5u) {
            const uint32_t h = 0x88000200u + id;
            if (!brush_known(h)) add_brush(h, kCol[id], id != 5u);   // 5 = hollow
            return h;
        }
        return 0x88000001u; });
    GD("GetDeviceCaps",2,[](Cpu&c){ uint32_t cap=c.arg(1);
        if(cap==8) return wx86_screen_w();    // HORZRES
        if(cap==10) return wx86_screen_h();   // VERTRES
        if(cap==12) return 32u;               // BITSPIXEL
        if(cap==14) return 1u;                // PLANES
        return 0u; });
    GD("CreateCompatibleDC",1,[](Cpu&){ return 0x87000002u; });
    GD("DeleteDC",1,[](Cpu&){ return 1u; });
    GD("DeleteObject",1,[](Cpu&c){
        // TEMP diag: a live palette that gets deleted names the caller. 12 max.
        if (gdi_find_pal(c.arg(0))) {
            static int n = 0;
            if (n < 12) { ++n; char m[128];
                std::snprintf(m, sizeof m, "gdi: DeleteObject palette h=%08x caller=%08x%s",
                              c.arg(0), c.read_u32(c.reg(R_ESP)), n == 12 ? " (suite muette)" : "");
                wx86_vita_progress_c(m); }
        }
        gdi_release_pal(c.arg(0)); return 1u; });
    GD("SelectObject",2,[](Cpu&c){ g_selObj = c.arg(1); return 0x88000011u; });
    GD("GetSystemPaletteEntries",4,[](Cpu&c){
        // The entries of the palette currently realized on the display.
        return gdi_read_entries(c, g_gdiPal, c.arg(1), c.arg(2), c.arg(3)); });
    GD("GetPaletteEntries",4,[](Cpu&c){
        // The entries of THIS logical palette handle.
        GdiPal* p = gdi_find_pal(c.arg(0));
        return gdi_read_entries(c, p ? p->e : g_gdiPal, c.arg(1), c.arg(2), c.arg(3), c.arg(0), p != nullptr); });
    GD("CreatePalette",1,[](Cpu&c){ // LOGPALETTE{palVersion, palNumEntries, palPalEntry[]}
        const uint32_t lp = c.arg(0);
        uint8_t hdr[4] = {0,0,0,0};
        if (lp) c.read(lp, hdr, 4);
        const uint32_t n = (uint32_t)hdr[2] | ((uint32_t)hdr[3] << 8);   // palNumEntries
        GdiPal* p = gdi_new_pal();
        if (!p) return 0u;
        uint32_t w = 0;
        if (lp && n) {
            const uint32_t cnt = n > 256u ? 256u : n;
            for (uint32_t i = 0; i < cnt; ++i) {
                uint8_t e[4];
                if (!c.read(lp + 4 + i * 4, e, 4)) break;
                p->e[i * 4 + 0] = e[2];     // B
                p->e[i * 4 + 1] = e[1];     // G
                p->e[i * 4 + 2] = e[0];     // R
                p->e[i * 4 + 3] = 0;
                ++w;
            }
            g_gdiPalSeen += w;
        }
        if (!g_gdiFirstPal) g_gdiFirstPal = p->handle;
        // Before the first RealizePalette, GetSystemPaletteEntries(hdc) in
        // FUN_0045ced0 must return a populated table, and EMPIRES never calls
        // RealizePalette: it creates a new GDI palette for every screen and
        // expects that palette on the display. Mirror EVERY palette created
        // while nothing is realized (§41.50): the old first-palette-only guard
        // left the display table on the boot palette, so each screen change
        // that fell back to the GDI table showed rainbow colours.
        // D2_PAL_GDICREATE=0 restores the old first-palette-only mirror.
        static const bool mirrorAll = []{ const char* e = std::getenv("D2_PAL_GDICREATE");
            return !(e && e[0] == '0' && e[1] == 0); }();
        if (!g_gdiAnyRealized && (mirrorAll || p->handle == g_gdiFirstPal)) {
            std::memcpy(g_gdiPal, p->e, sizeof g_gdiPal);
            g_gdiActivePal = p->handle;
            gdi_publish_palette();
        }
        { static int nlog = 0; if (nlog < 16) { ++nlog; char m[160];
            std::snprintf(m, sizeof m, "gdi: CreatePalette h=%08x n=%u nz=%d caller=%08x%s",
                          p->handle, n, gdi_pal_nz(p->e), c.read_u32(c.reg(R_ESP)),
                          nlog == 16 ? " (suite muette)" : "");
            wx86_vita_progress_c(m); } }
        return p->handle; });
    GD("SelectPalette",3,[](Cpu&c){
        const uint32_t hdc = c.arg(0), h = c.arg(1);
        const uint32_t prev = gdi_get_dc_pal(hdc);
        gdi_set_dc_pal(hdc, h);
        return prev; });
    GD("RealizePalette",1,[](Cpu&c){ // RealizePalette(hdc): selected table becomes live
        const uint32_t hdc = c.arg(0);
        const uint32_t sel = gdi_get_dc_pal(hdc);
        GdiPal* p = sel ? gdi_find_pal(sel) : nullptr;
        if (!p && !g_gdiAnyRealized && g_gdiFirstPal) p = gdi_find_pal(g_gdiFirstPal);
        if (!p) { if (g_gdiPalSeen) { gdi_publish_palette(); return 1u; } return 0u; }
        const uint32_t prev = g_gdiActivePal;
        bool changed = (p->handle != prev);
        if (!changed)
            for (int i = 0; i < 1024; ++i)
                if (g_gdiPal[i] != p->e[i]) { changed = true; break; }
        std::memcpy(g_gdiPal, p->e, sizeof g_gdiPal);
        g_gdiActivePal = p->handle;
        g_gdiAnyRealized = true;
        gdi_publish_palette();
        if (changed) {
            static int nlog = 0;
            if (nlog < 24) { ++nlog; char m[192];
                std::snprintf(m, sizeof m,
                    "gdi: RealizePalette hdc=%08x h=%08x nz=%d e16=%06x prec=%08x caller=%08x%s",
                    hdc, p->handle, gdi_pal_nz(p->e), gdi_rgb16(p->e), prev,
                    c.read_u32(c.reg(R_ESP)), nlog == 24 ? " (suite muette)" : "");
                wx86_vita_progress_c(m); }
        }
        return g_gdiPalSeen ? 1u : 0u; });
    GD("SetDeviceGammaRamp",2,[](Cpu&){ return 1u; });
    GD("GetDeviceGammaRamp",2,[](Cpu&){ return 1u; });
    GD("StretchDIBits",13,[](Cpu&){ return 0u; });
    GD("GdiFlush",0,[](Cpu&){ return 1u; });
    GD("GdiSetBatchLimit",1,[](Cpu&){ return 1u; });
    GD("CreateFontA",14,[](Cpu&){ return 0x88400000u; });
    GD("SetTextColor",2,[](Cpu&c){
        const uint32_t hdc = c.arg(0), col = c.arg(1) & 0x00FFFFFFu;
        g_lastTextColor = col; note_dc_colour(hdc, col);
        // One line per DISTINCT (dc, colour): the tooltip's 5 shadow passes and
        // the white main pass must show as different colours here, or the guest
        // really asks for one colour and the "bold" look comes from its own
        // offsets (in which case the port must not thicken it further).
        // callers: (2026-12-15 14:44) the tooltip text colour is the game's own
        // SetTextColor value and it is NOT white (772160 on that run, 93ea67 on
        // the one before) while the same bar draws white for another tooltip.
        // The return address names the code that passes the colour, so the
        // next build can read where that value is computed instead of guessing.
        const uint32_t ret = c.read_u32(c.reg(R_ESP));
        static uint32_t seen[40]; static int nseen = 0; static int nlog = 0;
        const uint32_t key = (hdc * 2654435761u) ^ col;
        bool dup = false;
        for (int i = 0; i < nseen; ++i) if (seen[i] == key) { dup = true; break; }
        if (!dup && nseen < 40) seen[nseen++] = key;
        if (!dup && nlog < 40) { ++nlog; char m[144];
            std::snprintf(m, sizeof m, "gdi: SetTextColor hdc=0x%08x couleur=%06x caller=%08x%s",
                          hdc, col, ret, nlog == 40 ? " (suite muette)" : "");
            wx86_vita_progress_c(m); }
        return 0u; });
    GD("SetBkMode",2,[](Cpu&){ return 1u; });
    GD("SetBkColor",2,[](Cpu&){ return 0u; });
    GD("GetTextExtentPoint32A",4,[](Cpu&c){ return text_extent(c,"32A"); });
    GD("GetTextExtentPointA",4,[](Cpu&c){ return text_extent(c,"A"); });
    GD("GetDIBColorTable",4,[](Cpu&){ return 256u; });
    GD("SetPaletteEntries",4,[](Cpu&c){ return gdi_store_entries(c,c.arg(0),c.arg(1),c.arg(2),c.arg(3)); });
    GD("AnimatePalette",4,[](Cpu&c){ gdi_store_entries(c,c.arg(0),c.arg(1),c.arg(2),c.arg(3)); return 1u; });
    GD("UnrealizeObject",1,[](Cpu&){ return 1u; });
    GD("SetStretchBltMode",2,[](Cpu&){ return 1u; });
    // PatBlt: the ROPs that paint a solid colour now really paint it, using
    // the brush the guest last selected. Every other ROP keeps the old answer.
    GD("PatBlt",6,[](Cpu&c)->uint32_t{
        const uint32_t hdc = c.arg(0), rop = c.arg(5);
        const int x = (int)c.arg(1), y = (int)c.arg(2), w = (int)c.arg(3), h = (int)c.arg(4);
        uint32_t col = 0; int have = 0;
        if      (rop == 0x00F00021u) have = brush_color(g_selObj, &col);   // PATCOPY
        else if (rop == 0x00000042u) { col = 0x000000u; have = 1; }        // BLACKNESS
        else if (rop == 0x00FF0062u) { col = 0xFFFFFFu; have = 1; }        // WHITENESS
        else return 1u;
        int rows = 0;
        if (have && d2_gdi_fill) rows = d2_gdi_fill(hdc, x, y, w, h, col, 1);
        static int n = 0; if (n < 8) { ++n; char m[144];
            std::snprintf(m, sizeof m, "gdi: PatBlt rop=0x%08x %d,%d %dx%d couleur=%06x (%d lignes)",
                          rop, x, y, w, h, col & 0xFFFFFFu, rows);
            wx86_vita_progress(m); }
        return 1u; });
    // Line-drawing family (never called by D2 binaries, per the original
    // note above EnableWindow): TRUE / a non-null handle, no real drawing —
    // a caller is entitled to read back the previous pen position.
    static uint32_t s_penX=0, s_penY=0;
    GD("MoveToEx",4,[](Cpu&c){ uint32_t p=c.arg(3);
        if(p){ c.write_u32(p,s_penX); c.write_u32(p+4,s_penY); }
        s_penX=c.arg(1); s_penY=c.arg(2); return 1u; });
    GD("LineTo",3,[](Cpu&c){ s_penX=c.arg(1); s_penY=c.arg(2); return 1u; });
    GD("CreatePen",3,[](Cpu&){ static uint32_t h=0x88300000u; return h++; });
    GD("CreateSolidBrush",1,[](Cpu&c){ return new_brush(c.arg(0), true); });
    // CreateBrushIndirect: LOGBRUSH {UINT lbStyle; COLORREF lbColor; LONG lbHatch}
    // style 0 = BS_SOLID, the only style with a plain colour.
    GD("CreateBrushIndirect",1,[](Cpu&c)->uint32_t{
        const uint32_t lp = c.arg(0);
        if (!lp) return new_brush(0u, false);
        const uint32_t style = c.read_u32(lp), col = c.read_u32(lp + 4);
        return new_brush(col, style == 0u); });
    GD("CreateBitmap",5,[](Cpu&){ static uint32_t h=0x88700000u; return h++; });
    GD("CreateCompatibleBitmap",3,[](Cpu&){ static uint32_t h=0x88780000u; return h++; });
    GD("CreateDCA",4,[](Cpu&){ return 0x87000005u; });
    GD("GetCharWidthA",4,[](Cpu&c){ uint32_t f=c.arg(1),l=c.arg(2),b=c.arg(3);
        if(b) for(uint32_t i=0;i<=l-f&&i<256;i++) c.write_u32(b+4*i,8); return 1u; });
    GD("GetPixel",3,[](Cpu&){ return 0u; });
}
