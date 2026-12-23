// ddraw_emul.cpp — see ddraw_emul.h.
//
// One physical display, one palette, one flip chain: that is the whole model.
// Everything the guest can observe (descriptors, caps, pitch, palette entries)
// is derived from the surfaces this file actually owns, so a guest that draws
// into a locked pointer is drawing into exactly the bytes the presenter reads.
//
// Layout facts this file depends on, taken from ddraw.h (DirectX 3 era):
//   DDSURFACEDESC  size 108 (0x6C): size 0, flags 4, h 8, w 0x0C, pitch 0x10,
//     backbuffer count 0x14, lpSurface 0x24, pixelformat 0x48, caps 0x68.
//   DDSURFACEDESC2 size 124 (0x7C): same offsets for every field used here
//     (DDSCAPS2 starts at 0x68 with dwCaps first).
//   DDPIXELFORMAT  32 bytes: size 0, flags 4, fourcc/bitcount 8/0x0C,
//     R 0x10, G 0x14, B 0x18, A 0x1C.
//   DDBLTFX        dwFillColor at 0x50 (dwSize 0x64); see fill_colour().
#include "ddraw_emul.h"
#include "runtime/bridge.h"
#include "runtime/cpu.h"
#include "runtime/guest_scratch.h"
#include "runtime/gil.h"            // gil::Release: the guest callback must not run under
                                    // the GIL this shim body already holds (guest_call)
#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include "win32_shims_window.h"   // wx86_get_cursor: what the guest's GetCursorPos returns
using namespace d2rt;
extern uint32_t g_d2base;   // tools/rt_boot.cpp: guest EXE load base

namespace {

// ---- results ---------------------------------------------------------------
// DD_OK is 0; DDERR_GENERIC is literally E_FAIL (that is what the pre-shim
// stub returned and what a machine with no driver reports); DDERR_INVALIDPARAMS
// is literally E_INVALIDARG. For "not implemented" this file deliberately
// returns E_NOTIMPL rather than inventing a DDERR_* numeric code: any guest
// checks FAILED(hr), and a wrong specific code would be worse than an honest
// generic failure.
constexpr uint32_t kOk           = 0u;
constexpr uint32_t kGeneric      = 0x80004005u;   // DDERR_GENERIC
constexpr uint32_t kInvalidParam = 0x80070057u;   // DDERR_INVALIDPARAMS
constexpr uint32_t kNotImpl      = 0x80004001u;   // E_NOTIMPL (see above)
constexpr uint32_t kNoInterface  = 0x80004002u;   // E_NOINTERFACE

// ---- DDSURFACEDESC / DDSCAPS / DDBLT ---------------------------------------
constexpr uint32_t DDSD_CAPS             = 0x00000001u;
constexpr uint32_t DDSD_HEIGHT           = 0x00000002u;
constexpr uint32_t DDSD_WIDTH            = 0x00000004u;
constexpr uint32_t DDSD_PITCH            = 0x00000008u;
constexpr uint32_t DDSD_PIXELFORMAT      = 0x00001000u;
constexpr uint32_t DDSD_LPSURFACE        = 0x00000800u;
constexpr uint32_t DDSCAPS_BACKBUFFER    = 0x00000004u;
constexpr uint32_t DDSCAPS_COMPLEX       = 0x00000008u;
constexpr uint32_t DDSCAPS_FLIP          = 0x00000010u;
constexpr uint32_t DDSCAPS_OFFSCREENPLAIN= 0x00000040u;
constexpr uint32_t DDSCAPS_PALETTE       = 0x00000100u;
constexpr uint32_t DDSCAPS_PRIMARYSURFACE= 0x00000200u;
constexpr uint32_t DDBLT_WAIT            = 0x01000000u;
constexpr uint32_t DDBLT_KEYSRC          = 0x00008000u;
constexpr uint32_t DDBLT_COLORFILL       = 0x00000400u;
constexpr uint32_t DDBLTFAST_SRCCOLORKEY = 0x00000001u;
constexpr uint32_t DDBLTFAST_WAIT        = 0x00000010u;
constexpr uint32_t DDPF_PALETTEINDEXED8  = 0x00000020u;
constexpr uint32_t DDPF_RGB              = 0x00000040u;

// ---- state -----------------------------------------------------------------
constexpr uint32_t MAGIC_DEV  = 0x44445731u;   // 'DDW1'
constexpr uint32_t MAGIC_SURF = 0x44535552u;   // 'DSUR'
constexpr uint32_t MAGIC_PAL  = 0x4450414Cu;   // 'DPAL'
constexpr uint32_t MAGIC_CLIP = 0x44434C50u;   // 'DCLP'

struct Surface {
    uint32_t obj = 0;        // guest object VA (vtable pointer lives at obj+0)
    uint32_t px  = 0;        // guest pixel memory
    uint32_t pal = 0;        // attached palette object (0 = device palette)
    uint32_t next = 0;       // next surface in the flip chain (circular)
    uint32_t ck  = 0, ckLo = 0, ckHi = 0;   // src colour key (DDCKEY_SRCBLT)
    int w = 0, h = 0, pitch = 0, bpp = 0;
    uint32_t caps = 0;
    uint32_t hdc = 0;        // placeholder HDC handed out by GetDC (see below)
    int locks = 0;
    bool alive = false;
    bool borrowed = false;   // guest supplied the memory (DDSD_LPSURFACE)
};

struct Palette {
    uint32_t obj = 0;
    uint8_t e[1024];         // 256 * B,G,R,0 — already in the presenter's order
    bool alive = false;
};

// A clipper exists so the guest's window binding has somewhere to live. There
// is no clip list: one display, every surface full-screen, so a list could not
// remove anything visible (see the IDirectDrawClipper section).

Cpu*    g_cpu = nullptr;
Bridge* g_br  = nullptr;
ddraw::HostOps g_ops;
bool    g_built = false;
bool    g_armed = true;

struct Clip {
    uint32_t obj = 0;
    uint32_t hwnd = 0;       // whatever SetHWnd recorded; 0 = never set
    bool alive = false;
};

std::vector<Surface> g_surf;
std::vector<Palette> g_pal;
std::vector<Clip>    g_clip;

uint32_t g_devObj   = 0;      // guest IDirectDraw, 0 until DirectDrawCreate
uint32_t g_primary  = 0;      // guest primary surface object
uint32_t g_front    = 0;      // guest object the player currently sees
uint32_t g_devPal   = 0;      // last palette bound to the device
int      g_devW = 800, g_devH = 600, g_devBpp = 8;
uint32_t g_coop = 0;

uint32_t g_vtDD[24] = {0}, g_vtSurf[36] = {0}, g_vtPal[7] = {0}, g_vtClip[9] = {0};
uint32_t g_vtDDVa = 0, g_vtSurfVa = 0, g_vtPalVa = 0, g_vtClipVa = 0;

unsigned long long g_flips = 0, g_locks = 0, g_blts = 0;
extern "C" uint32_t ddraw_flip_count(void){ return (uint32_t)g_flips; }   // P6
// Screen table the guest set through GDI (win32_shims_gdi32.cpp): declared
// here because present_surface() below consults it when the guest bound no
// IDirectDrawPalette at all. See ddraw_note_gdi_palette() further down.
static uint8_t g_gdiDevPal[1024];
static bool    g_gdiDevPalOn = false;
uint32_t g_miss[4] = {0, 0, 0, 0};      // one bit per unimplemented slot

void jp(const char* fmt, ...) {
    char line[256];
    va_list ap; va_start(ap, fmt); vsnprintf(line, sizeof line, fmt, ap); va_end(ap);
    if (g_ops.log) g_ops.log(line); else std::printf("%s\n", line);
}

// Guest return address of the call currently inside a shim: [esp] at trap
// entry (the same rule CallWindowProcA relies on). Printed as caller=%08x so
// one log line names the Ghidra function: who:0x<caller - 0x3500000>.
uint32_t guest_caller(Cpu& c) { return c.read_u32(c.reg(R_ESP)); }

// A colour fill is a CLEAR, not a frame. EMPIRES clears the primary and the
// image only appears with the blits that follow it; presenting the clear on
// its own made every "images=" figure count a blank screen as a frame (the
// "6 presents, all black" run). Default: do not present a bare fill.
// D2_DDPRESENT_FILL=1 restores the old behaviour for an A/B.
bool present_on_fill() {
    static int v = -1;
    if (v < 0) {
        const char* e = std::getenv("D2_DDPRESENT_FILL");
        v = (e && *e && std::strcmp(e, "0") != 0) ? 1 : 0;
    }
    return v != 0;
}

// D2_GDIPRESENT=0 turns off the present that follows a GDI paint on the
// primary (see ddraw_gdi_painted). Default: on.
bool gdi_present_on() {
    static int v = -1;
    if (v < 0) {
        const char* e = std::getenv("D2_GDIPRESENT");
        v = (e && *e && std::strcmp(e, "0") == 0) ? 0 : 1;
    }
    return v != 0;
}

// DDBLTFX -> the fill colour, at the offset its own dwSize says it is.
// The documented layout is dwSize 0, dwDDFX 4, dwROP 8, dwDDROP 12,
// dwRotationAngle 16, dwZBufferOpCode 20, dwZBufferLow 24, dwZBufferHigh 28,
// dwZBufferBaseDest 32, dwZDestConstBitDepth 36, dwZDestConst 40,
// dwZSrcConstBitDepth 44, dwZSrcConst 48, dwAlphaEdgeBlendBitDepth 52,
// dwAlphaEdgeBlend 56, dwReserved 60, dwAlphaDestConstBitDepth 64,
// dwAlphaDestConst 68, dwAlphaSrcConstBitDepth 72, dwAlphaSrcConst 76,
// dwFillColor 80 (0x50), then the two colour keys -- 100 bytes in all.
// This file used to read 0x2C (= dwZSrcConstBitDepth) and the 2026-12-11 log
// proves it was the wrong field: the "colour" it cleared the primary with was
// 000320 at 800x600 and 000280 at 640x480, i.e. the screen WIDTH, never a
// colour. A guest that passes a shorter, older structure keeps the old offset
// so its behaviour cannot change.
uint32_t fill_colour(Cpu& c, uint32_t fx) {
    const uint32_t size = c.read_u32(fx);
    return c.read_u32(fx + (size == 0x64u ? 0x50u : 0x2Cu));
}

// One line per distinct unimplemented slot: a per-frame miss would flood the
// log, and the first occurrence is what identifies the missing feature.
uint32_t notimpl(uint32_t slot, const char* name) {
    uint32_t& w = g_miss[(slot >> 5) & 3u];
    const uint32_t bit = 1u << (slot & 31u);
    if (!(w & bit)) { w |= bit; jp("[ddraw] NON IMPLEMENTE: %s (creneau %u) -> E_NOTIMPL", name, slot); }
    return kNotImpl;
}

// GDI palette -> screen table. On Windows, realising a palette (or setting its
// entries on the display DC) is what changes the colours on screen; an 8bpp
// guest can do that without ever touching IDirectDrawPalette. Nothing here
// overrides a DirectDraw palette: present_surface() prefers s->pal/g_devPal and
// only falls back to this table when the guest bound none.
extern "C" void ddraw_note_gdi_palette(const uint8_t* bgr){
    if (!bgr) return;
    std::memcpy(g_gdiDevPal, bgr, sizeof g_gdiDevPal);
    g_gdiDevPalOn = true;
    uint32_t nz = 0;
    for (int e = 0; e < 256; ++e)
        if (bgr[e*4+0] || bgr[e*4+1] || bgr[e*4+2]) ++nz;
    uint32_t sum = 2166136261u;
    for (int i = 0; i < 1024; i += 4) {
        sum = (sum ^ bgr[i + 0]) * 16777619u;
        sum = (sum ^ bgr[i + 1]) * 16777619u;
        sum = (sum ^ bgr[i + 2]) * 16777619u;
    }
    static uint32_t lastSum = 0; static int said = 0;
    if (!said || sum != lastSum) {
        if (said < 16) {
            ++said; lastSum = sum;
            const uint32_t e16 = ((uint32_t)bgr[16*4+2] << 16) |
                                 ((uint32_t)bgr[16*4+1] << 8) | bgr[16*4+0];
            jp("[ddraw] palette GDI recue: entrees non nulles=%u/256 e16=%06x sum=%08x%s",
               nz, e16, sum, said == 16 ? " (suite muette)" : "");
        }
    }
}

// Slot namespacing for that bitmap. g_miss is ONE 128-bit set shared by every
// vtable, so the clipper's slots 0..8 would collide with IDirectDraw's (4 =
// CreateClipper, 7 = DuplicateSurface, 9 = EnumSurfaces): a clipper miss would
// be silenced by an unrelated slot already marked, or the reverse. DD uses
// 0..23, Surface 0..35, so the clipper starts at 96 and keeps its own bits.
constexpr uint32_t kMissClipBase = 96u;
uint32_t notimpl_clip(uint32_t slot, const char* name) {
    return notimpl(kMissClipBase + slot, name);
}

uint32_t alloc_obj(uint32_t vt, uint32_t magic, uint32_t index) {
    const uint32_t o = wx86_scratch_alloc(16);
    if (!o) return 0;
    Cpu& c = *g_cpu;
    c.write_u32(o + 0, vt);
    c.write_u32(o + 4, index);
    c.write_u32(o + 8, magic);
    c.write_u32(o + 12, 1);
    return o;
}

Surface* surf_of(Cpu& c, uint32_t self) {
    if (!self || c.read_u32(self + 8) != MAGIC_SURF) return nullptr;
    const uint32_t i = c.read_u32(self + 4);
    if (i >= g_surf.size() || !g_surf[i].alive) return nullptr;
    return &g_surf[i];
}
Palette* pal_of(Cpu& c, uint32_t self) {
    if (!self || c.read_u32(self + 8) != MAGIC_PAL) return nullptr;
    const uint32_t i = c.read_u32(self + 4);
    if (i >= g_pal.size() || !g_pal[i].alive) return nullptr;
    return &g_pal[i];
}
Clip* clip_of(Cpu& c, uint32_t self) {
    if (!self || c.read_u32(self + 8) != MAGIC_CLIP) return nullptr;
    const uint32_t i = c.read_u32(self + 4);
    if (i >= g_clip.size() || !g_clip[i].alive) return nullptr;
    return &g_clip[i];
}

void zero_guest(uint32_t va, uint32_t n) {
    if (void* hp = g_cpu->hostptr(va, n)) { std::memset(hp, 0, n); return; }
    static const uint8_t z[1024] = {0};
    for (uint32_t o = 0; o < n; o += (uint32_t)sizeof z)
        g_cpu->write(va + o, z, std::min<uint32_t>((uint32_t)sizeof z, n - o));
}

// ---- descriptors -----------------------------------------------------------
struct Desc {
    uint32_t size = 0, flags = 0, caps = 0, lpsurf = 0;
    int w = 0, h = 0, pitch = 0, back = 0;
};

bool desc_parse(Cpu& c, uint32_t va, Desc& d) {
    d.size = c.read_u32(va);
    if (d.size != 108u && d.size != 124u) return false;
    d.flags  = c.read_u32(va + 0x04);
    d.h      = (int)c.read_u32(va + 0x08);
    d.w      = (int)c.read_u32(va + 0x0C);
    d.pitch  = (int)c.read_u32(va + 0x10);
    d.back   = (int)c.read_u32(va + 0x14);
    d.lpsurf = c.read_u32(va + 0x24);
    d.caps   = c.read_u32(va + 0x68);
    return true;
}

void pixfmt_write(Cpu& c, uint32_t va, int bpp) {
    for (int i = 0; i < 8; ++i) c.write_u32(va + 4u * i, 0);
    c.write_u32(va, 32);
    if (bpp == 8) {
        c.write_u32(va + 0x04, DDPF_PALETTEINDEXED8);
        c.write_u32(va + 0x0C, 8);
    } else if (bpp == 16) {
        c.write_u32(va + 0x04, DDPF_RGB); c.write_u32(va + 0x0C, 16);
        c.write_u32(va + 0x10, 0xF800u); c.write_u32(va + 0x14, 0x07E0u); c.write_u32(va + 0x18, 0x001Fu);
    } else {
        c.write_u32(va + 0x04, DDPF_RGB); c.write_u32(va + 0x0C, 32);
        c.write_u32(va + 0x10, 0x00FF0000u); c.write_u32(va + 0x14, 0x0000FF00u); c.write_u32(va + 0x18, 0x000000FFu);
    }
}

// Fills the caller's descriptor. dwSize is the caller's own value: it is what
// tells the DDraw ABI which struct the guest passed, so it must survive.
void desc_fill(Cpu& c, uint32_t va, const Surface& s) {
    uint32_t size = c.read_u32(va);
    if (size != 108u && size != 124u) size = 108u;
    for (uint32_t o = 0; o < size; o += 4u) c.write_u32(va + o, 0);
    c.write_u32(va + 0x00, size);
    c.write_u32(va + 0x04, DDSD_CAPS | DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH | DDSD_PIXELFORMAT | DDSD_LPSURFACE);
    c.write_u32(va + 0x08, (uint32_t)s.h);
    c.write_u32(va + 0x0C, (uint32_t)s.w);
    c.write_u32(va + 0x10, (uint32_t)s.pitch);
    c.write_u32(va + 0x14, 0);
    c.write_u32(va + 0x24, s.px);
    pixfmt_write(c, va + 0x48, s.bpp);
    c.write_u32(va + 0x68, s.caps);
}

// ---- surfaces --------------------------------------------------------------
uint32_t surface_new(int w, int h, int bpp, uint32_t caps, uint32_t px, bool borrowed) {
    if (w <= 0 || h <= 0 || (bpp != 8 && bpp != 16 && bpp != 32)) return 0;
    Surface s;
    s.w = w; s.h = h; s.bpp = bpp;
    // Pitch is exactly w*(bpp/8): the host presenter walks rows at that stride,
    // and the guest is told this value, so both sides agree. (Windows pads 8bpp
    // to 4 bytes; nothing consumes the padding here, and a padded stride would
    // make every presented row drift by 3*w bytes.)
    s.pitch = w * (bpp / 8);
    s.caps = caps;
    s.px = px;
    s.borrowed = borrowed;
    if (!borrowed) {
        const uint32_t n = (uint32_t)s.pitch * (uint32_t)h;
        s.px = g_ops.va_alloc ? g_ops.va_alloc(n) : 0;
        if (!s.px) { jp("[ddraw] surface %dx%dx%d: memoire refusee (%u o)", w, h, bpp, n); return 0; }
        zero_guest(s.px, n);        // half-painted first frame must not show allocator leftovers
    }
    g_surf.push_back(s);
    const uint32_t idx = (uint32_t)g_surf.size() - 1;
    const uint32_t obj = alloc_obj(g_vtSurfVa, MAGIC_SURF, idx);
    if (!obj) { g_surf.pop_back(); return 0; }
    g_surf[idx].obj = obj;
    g_surf[idx].alive = true;
    return obj;
}

// PALETTEENTRY is R,G,B,flags; the presenter takes DIB order B,G,R,0 (the
// same array GetDIBColorTable produces). Converting once, here, is what keeps a
// wrong-channel palette from looking like a rendering bug later.
uint32_t pal_new(Cpu& c, uint32_t entries_va) {
    Palette p;
    p.alive = true;
    std::memset(p.e, 0, sizeof p.e);
    if (entries_va) {
        uint8_t raw[1024];
        if (!c.read(entries_va, raw, sizeof raw)) {
            jp("[ddraw] CreatePalette: table illisible a 0x%08x", entries_va);
            return 0;
        }
        for (int i = 0; i < 256; ++i) {
            p.e[i * 4 + 0] = raw[i * 4 + 2];
            p.e[i * 4 + 1] = raw[i * 4 + 1];
            p.e[i * 4 + 2] = raw[i * 4 + 0];
            p.e[i * 4 + 3] = 0;
        }
    }
    g_pal.push_back(p);
    const uint32_t idx = (uint32_t)g_pal.size() - 1;
    const uint32_t obj = alloc_obj(g_vtPalVa, MAGIC_PAL, idx);
    if (!obj) { g_pal.pop_back(); return 0; }
    g_pal[idx].obj = obj;
    return obj;
}

void surf_link(uint32_t from, uint32_t to) {
    Surface* s = surf_of(*g_cpu, from);
    if (s) s->next = to;
}

// ---- A1/B7: colour-table diagnostics and the last-good hold ---------------
// A1: how many of a 256-entry table are valid. The full count is needed here,
// not the early-exit "is it empty" test the choice below uses.
int pal_count(const uint8_t* t){
    if (!t) return 0;
    int nz = 0;
    for (int e = 0; e < 256; ++e)
        if (t[e * 4] || t[e * 4 + 1] || t[e * 4 + 2]) ++nz;
    return nz;
}
// A1: which table the screen uses, and how many valid entries each source has.
// Logged only when the (source, counts) tuple CHANGES, so a menu that alternates
// between two tables names itself instead of needing 60 lines a second.
// id: 0 = none, 1 = the DDraw object's table, 2 = the GDI table.
void pal_log_state(int id, int nzDD, int nzGDI){
    static int lastId = -1, lastDD = -1, lastGDI = -1;
    if (id == lastId && nzDD == lastDD && nzGDI == lastGDI) return;
    lastId = id; lastDD = nzDD; lastGDI = nzGDI;
    jp("[ddraw] palette ecran: source=%s entrees DDraw=%d/256 GDI=%d/256",
       id == 2 ? "GDI" : id == 1 ? "DDraw" : "aucune", nzDD, nzGDI);
}
// B7: hold the last COMPLETE table (>=192 valid entries) and fill ONLY the empty
// entries of the table in use from it. The 2026-12-09 log shows the presented
// table dropping to 79/256 and 143/256 while the menu is on screen: the guest
// animates a few ranges, and every entry it did not write keeps the colour of
// whatever palette was there before. That mixture is the psychedelic menu. The
// guest's own colours are never overwritten -- only holes are filled.
// D2_PAL_HOLD=0 restores "present the chosen table untouched".
bool pal_hold_on(){
    static int v = -1;
    if (v < 0) { const char* e = std::getenv("D2_PAL_HOLD"); v = (e && *e && e[0] == '0') ? 0 : 1; }
    return v != 0;
}
const uint8_t* pal_hold(const uint8_t* t, int nz, int* outFilled){
    static uint8_t good[1024]; static bool goodOn = false;
    static uint8_t merged[1024];
    *outFilled = 0;
    if (!t) return t;
    if (nz >= 192) { std::memcpy(good, t, sizeof good); goodOn = true; return t; }
    if (!goodOn || !pal_hold_on()) return t;
    std::memcpy(merged, t, sizeof merged);
    int filled = 0;
    for (int e = 0; e < 256; ++e) {
        uint8_t* d = merged + e * 4;
        if (d[0] || d[1] || d[2]) continue;
        const uint8_t* s2 = good + e * 4;
        if (!s2[0] && !s2[1] && !s2[2]) continue;
        d[0] = s2[0]; d[1] = s2[1]; d[2] = s2[2];
        ++filled;
    }
    *outFilled = filled;
    return filled ? merged : t;
}

// The table present_surface() below actually shows on screen, for a surface's
// palette handle: bound palette (or the first live one when the guest never
// called SetPalette), the GDI fallback when that table carries no colour
// (<= 1 non-zero entry), and pal_hold() to fill the holes.
//
// This exists because GDI text goes through the SAME mapping: d2_gdi_text_out()
// maps the requested colour to an index with nearest(), and the 2026-12-09 log
// shows what happened when it was handed the SURFACE's own table instead --
// `texte: hdc=0x87000311 x=347 y=239 couleur=01cfca 'Single Player'` chose
// idx=18, a dark brown entry, while the screen table (source=GDI, e128=551709
// brown, e255=ffffff) held the white the menu wanted. Text is now mapped with
// the table that is on screen, not with a nearly empty surface table.
// Palette handle the PRIMARY surface is bound to (what the player sees);
// g_devPal when the guest never bound one to it.
uint32_t primary_pal_handle() {
    if (g_primary)
        for (Surface& s : g_surf)
            if (s.alive && s.obj == g_primary) return s.pal ? s.pal : g_devPal;
    return g_devPal;
}
const uint8_t* screen_entries_for(uint32_t palVA, int* outSrc, int* outFilled) {
    if (outSrc) *outSrc = 0;
    if (outFilled) *outFilled = 0;
    Palette* p = pal_of(*g_cpu, palVA);
    if (!p) {
        for (size_t i = 0; i < g_pal.size(); ++i)
            if (g_pal[i].alive) { p = &g_pal[i]; break; }
    }
    const uint8_t* t = p ? p->e : nullptr;
    int nz = t ? pal_count(t) : 0;
    if (outSrc) *outSrc = t ? 1 : 0;
    const int nzGDI = g_gdiDevPalOn ? pal_count(g_gdiDevPal) : 0;
    // SAME rule as present_surface(): a DDraw table with fewer than 192
    // entries is the one the presenter REJECTS in favour of the complete GDI
    // table. Mapping text with the rejected table is the brown menu text: the
    // 2026-12-09 log shows `palette ecran: source=GDI` for the frame and, two
    // seconds later, `[gdi] texte: palette de mapping source=DDraw` for the
    // label, which then asked for a colour of a table nobody sees.
    const bool ddraw_complete = t && nz >= 192;
    if (g_gdiDevPalOn && nzGDI >= 192 && !ddraw_complete) {
        t = g_gdiDevPal; nz = nzGDI;
        if (outSrc) *outSrc = 2;
    } else if ((!t || nz <= 1) && g_gdiDevPalOn && nzGDI > 1) {
        t = g_gdiDevPal; nz = nzGDI;
        if (outSrc) *outSrc = 2;
    }
    if (!t) return nullptr;
    int filled = 0;
    t = pal_hold(t, nz, &filled);
    if (outFilled) *outFilled = filled;
    return t;
}

// The 256 B,G,R,0 entries of the LAST PRESENTED 8bpp frame. GDI text drawn
// into a surface is mapped with THIS table, because these are the entries the
// player actually sees: an index taken from any other table can be a colour
// nobody sees (the brown menu text of 2026-12-09).
static uint8_t g_lastPal[1024];
static int     g_lastPalOn = 0;

// INK WATCH (2026-12-15 14:13: the tooltip is still the wrong colour). The
// drawer maps a requested colour to an index with ONE table, the pixels then sit
// in a surface and the frame is presented with ANOTHER table. This records what
// was asked for, the index chosen and the table used, so each present can say
// what that index LOOKS like now: `encre: demande=.. map=.. image=..`. Same table
// both times = the ink is right and the fault is elsewhere; different entry =
// the palette moved between the draw and the frame.
struct InkNote { int idx; uint32_t ref; };
static InkNote g_ink[12];
static int     g_inkN = 0;
static uint8_t g_mapPal[1024];
static int     g_mapPalOn = 0;

// Called by the text drawer (src/runtime/gdi_text.cpp) with the index it wrote.
extern "C" void ddraw_text_note(int idx, uint32_t colorref) {
    for (int i = 0; i < g_inkN; ++i)
        if (g_ink[i].idx == idx && g_ink[i].ref == colorref) return;
    if (g_inkN < 12) { g_ink[g_inkN].idx = idx; g_ink[g_inkN].ref = colorref; ++g_inkN; }
}

// PRESENT CHURN (2026-12-13: "ingame screen constantly flickers, moving the
// screen smears"). The port presents on every primary write, so the question is
// whether it hands the display the SAME picture again (a repeat: harmless, and
// the flicker is elsewhere) or a different one every time (churn). One field on
// the existing 10 s GetClipper line, no behaviour change. D2_PRESENTSTAT=0
// turns the sampling off.
static unsigned long long g_presN = 0, g_presSame = 0;
// BLACK FRAMES SHOWN (2026-12-14: "what about the screen flickering ingame").
// With the frame boundary honoured (`pompe=` equals `present=`) the display gets
// one complete guest frame per present, so a flicker can only come from WHICH
// frame is handed over. An all-black primary is the case that reads as a flash:
// the guest cleared the surface and the port showed it before the drawing came.
// Counted on the same 4096 samples as `identiques` and printed with "noires=".
static unsigned long long g_presBlack = 0;
// HOW MUCH OF THE PICTURE MOVES BETWEEN TWO PRESENTED FRAMES (2026-12-14 14:20:
// "what about the flickering though"). `identiques=` only says same or not.
// The SIZE of the change separates the two causes:
//   nearly all samples change -> two whole pictures alternate (a real flicker)
//   a part of them change      -> the port shows a frame the guest is still
//                                 drawing (partial updates: flicker + smear
//                                 from the same defect)
// Printed with "partiels=" and "complets=".
static unsigned long long g_presPart = 0, g_presFull = 0;
// 4096 samples, not 117. With 480 000 bytes and 117 samples the step is 4102
// bytes: a sprite, a HUD tile or a scroll strip smaller than ~4 KB changed NO
// sample, so a frame that plainly moved could count as `identiques`. The
// 2026-12-14 11:45 run reports 318/390 `identiques` in game with that coarseness,
// which cannot distinguish "the guest repeats a picture" from "the sampling is
// blind". 4 KB of samples over 480 KB (one byte every 117) still costs ~4 k byte
// loads per present.
static uint8_t  g_presSig[4096];
static int      g_presSigN = 0;

// MINIMAP PROBE, presented-path copy (temporary, 2026-12-15 17:58). The same
// probe in m_sf_getclipper never ran at 640x480: EMPIRES did not call
// GetClipper in that run, so the log had no `mini` line at all. This copy runs
// once from the 5 s present probe, which always runs. It finds the 280x140
// surface, then the image object that owns it (surface pointer at image+0x3c),
// then the object that holds the image at +0x168 (diam_map, Ghidra FUN_004f3ab0),
// and prints the guard fields FUN_004f3ab0 tests. Revert: delete this function
// and its call.
static void mini_probe_once(uint32_t nowMs) {
    static int did = 0;
    if (did || !g_cpu || nowMs <= 60000u) return;
    did = 1;
    uint32_t mva = 0;
    for (Surface& q : g_surf) if (q.alive && q.w == 280 && q.h == 140) mva = q.obj;
    if (!mva) { jp("[ddraw] mini objet: aucune surface 280x140"); return; }
    static uint8_t s2[65536];
    uint32_t miniImg = 0;
    for (uint32_t a = 0x03900000u; a < 0x06000000u && !miniImg; a += 65536u) {
        if (!g_cpu->read(a, s2, sizeof s2)) continue;
        for (uint32_t i = 0; i + 4 <= sizeof s2; i += 4) {
            uint32_t v; std::memcpy(&v, s2 + i, 4);
            if (v != mva) continue;
            if (a + i < 0x3cu) continue;
            miniImg = a + i - 0x3cu;
            break;
        }
    }
    if (!miniImg) { jp("[ddraw] mini objet: image du surf %08x introuvable", mva); return; }
    jp("[ddraw] mini objet: surf=%08x image=%08x", mva, miniImg);
    bool found = false;
    for (uint32_t a = 0x03900000u; a < 0x0a000000u && !found; a += 65536u) {
        if (!g_cpu->read(a, s2, sizeof s2)) continue;
        for (uint32_t i = 0; i + 4 <= sizeof s2 && !found; i += 4) {
            uint32_t v; std::memcpy(&v, s2 + i, 4);
            if (v != miniImg || a + i < 0x168u) continue;
            const uint32_t base = a + i - 0x168u;
            uint8_t bb[0x180];
            if (!g_cpu->read(base, bb, sizeof bb)) continue;
            auto bw = [&](uint32_t off) { uint32_t x = 0; std::memcpy(&x, bb + off, 4); return x; };
            const uint32_t img = bw(0x168);
            uint32_t i0 = 0, i6 = 0, i7 = 0, i3c = 0;
            uint8_t ib[0x40];
            if (img && g_cpu->read(img, ib, sizeof ib)) {
                std::memcpy(&i0, ib, 4);
                std::memcpy(&i6, ib + 0x18, 4);
                std::memcpy(&i7, ib + 0x1c, 4);
                std::memcpy(&i3c, ib + 0x3c, 4);
            }
            jp("[ddraw] mini objet: base=%08x [8]=%08x [1b]=%08x [1c]=%08x [5a]=%08x [3e]=%08x [3f]=%08x [4a]=%08x [4b]=%08x [10]=%08x [41]=%08x [e]=%08x image=[0]=%08x [6]=%d [7]=%d [3c]=%08x",
               base, bw(0x20), bw(0x6c), bw(0x70), img, bw(0xf8), bw(0xfc),
               bw(0x128), bw(0x12c), bw(0x40), bw(0x104), bw(0x38),
               i0, (int)i6, (int)i7, i3c);
            found = true;
        }
    }
    if (!found) jp("[ddraw] mini objet: aucun objet ne tient l'image %08x a +0x168", miniImg);
}

// SCREEN OBJECT PROBE. The Age of Kings draws its own cursor in FUN_0044aef0,
// which chooses the shape through the screen object's fields; the object is at
// [app+0x1c0], app = [guest 0x03a85e88] (DAT_00585e88). The field offsets below
// are re-derived from FUN_0044aef0 / FUN_0044a540 in EMPIRES2.EXE, which read
// mode [0x17], enable [0x4a], backup [0x2e], visible [0x50], chosen index
// [0x24], mode indices [0x22]/[0x23] and the position at the same offsets.
// Two lines per CHANGE (24 changes max) + one compact line every 15 s (16
// max), so a silent log means "fields never moved". Revert: delete this
// function and its call in ddraw_aoe_probe.
extern "C" int ddraw_guest_pointer(void);   // defined below (g_guestPtr)
// 1 while the game's own screen cursor is enabled ([screen+0x128] != 0).
// Menus and dialogs clear it and expect the Windows arrow (SetCursor). Read by
// the presenter: with g_guestPtr set it still draws its marker when this is 0.
static volatile int g_gameCursorShown = 0;
// 1 once the probe below has read the AoE1 screen object ([app+0x1c0]).
// EMPIRES2.EXE has no such object, so the probe never succeeds there and
// g_gameCursorShown stays 0 ("cursor hidden") for the whole run -- which kept
// the port's gold arrow on top of the game's own cursor. When the probe has no
// valid data, report "shown" so the presenter trusts ddraw_guest_pointer().
static volatile int g_screenCursorValid = 0;
static void probe_screen_cursor(Cpu* c, uint32_t tms) {
    uint32_t app = 0, scr = 0;
    if (!g_d2base) return;
    if (!c->read(g_d2base + 0x185e88u, &app, 4) || !app) return;
    if (!c->read(app + 0x1c0u, &scr, 4)) return;
    // 2026-12-16 (10:39 log): the screen object is at 0x077c0e00, above the
    // old 0x06000000 cap, so the "hors tas" branch hid it for the whole run.
    // No range check any more: read decides.
    static uint32_t badScr = 0; static int nbad = 0;
    uint8_t b[0x160];
    if (!scr || !c->read(scr, b, sizeof b)) {
        if (scr != badScr && nbad < 4) { badScr = scr; ++nbad;
            jp("[ddraw] ecran t=%u ms: app=%08x [app+1c0]=%08x illisible", (unsigned)tms, app, scr); }
        return;
    }
    auto dw = [&](uint32_t off) { uint32_t v = 0; std::memcpy(&v, b + off, 4); return v; };
    const uint32_t vt = dw(0), cnt = dw(0x10), cnt2 = dw(0x14), tbl = dw(0x58), mode = dw(0x5c);
    const uint32_t lx = dw(0x78), ly = dw(0x7c), px = dw(0x80), py = dw(0x84);
    const uint32_t outI = dw(0x88), inI = dw(0x8c), cur = dw(0x90), prev = dw(0x94);
    const uint32_t bak = dw(0xb8), en = dw(0x128), en2 = dw(0x12c);
    const uint32_t g4e = dw(0x138), g4f = dw(0x13c), vis = dw(0x140), tm = dw(0x144);
    const uint32_t f48 = dw(0x120), f47 = dw(0x11c), f49 = dw(0x124);
    const uint32_t f4b = dw(0x12c), f4c = dw(0x130), f2 = dw(0x08);
    g_gameCursorShown = (en != 0) ? 1 : 0;
    g_screenCursorValid = 1;
    uint32_t a54 = 0, a1cc = 0, a1d0 = 0, a1d4 = 0, a1b0 = 0, a1b4 = 0;
    {
        uint8_t ab[4];
        if (c->read(app + 0x54u, ab, 4)) std::memcpy(&a54, ab, 4);
        if (c->read(app + 0x1ccu, ab, 4)) std::memcpy(&a1cc, ab, 4);
        if (c->read(app + 0x1d0u, ab, 4)) std::memcpy(&a1d0, ab, 4);
        if (c->read(app + 0x1d4u, ab, 4)) std::memcpy(&a1d4, ab, 4);
        if (c->read(app + 0x1b0u, ab, 4)) std::memcpy(&a1b0, ab, 4);
        if (c->read(app + 0x1b4u, ab, 4)) std::memcpy(&a1b4, ab, 4);
    }
    uint32_t wrap = 0, w3c = 0;
    if (cur <= 32u) { wrap = dw(0x18u + 4u * cur);
        if (wrap >= 0x00400000u && wrap < 0x0a000000u) {
            uint8_t wb[4];
            if (c->read(wrap + 0x3cu, wb, 4)) std::memcpy(&w3c, wb, 4); } }
    // [+0x130] blocks show/hide, [+0x134] is the ready flag of FUN_0044a540,
    // and the restore request is the global 0x03a85e70 (DAT_00585e70). Print
    // them with the shape name at [+0x14c].
    const uint32_t s0 = dw(0x00), s4 = dw(0x04), sc = dw(0x0c), s58 = dw(0x58), s134 = dw(0x134);
    uint32_t gfl = 0, ge0 = 0, gdc = 0, avt = 0;
    { uint8_t gb[4];
      if (c->read(g_d2base + 0x185e70u, gb, 4)) std::memcpy(&gfl, gb, 4);
      if (c->read(g_d2base + 0x185e90u, gb, 4)) std::memcpy(&ge0, gb, 4);
      if (c->read(g_d2base + 0x185e8cu, gb, 4)) std::memcpy(&gdc, gb, 4);
      if (c->read(app, gb, 4)) std::memcpy(&avt, gb, 4); }
    char nm[17]; std::memcpy(nm, b + 0x14c, 16); nm[16] = 0;
    for (int i = 0; i < 16; ++i) { const unsigned char ch = (unsigned char)nm[i];
        if (ch < 0x20 || ch > 0x7e) nm[i] = 0; }
    // change key: everything FUN_0044aef0 tests or uses for the index
    static uint32_t kMode = 0xffffffffu, kEn = 0, kBak = 0, kVis = 0, kIdx = 0, kG = 0;
    static uint32_t kEn2 = 0, kA54 = 0, kA1cc = 0, kS134 = 0, kGfl = 0;
    const uint32_t kIdx2 = (cur << 24) ^ (prev << 16) ^ (outI << 8) ^ inI;
    const uint32_t kG2 = (g4e ? 1u : 0u) | (g4f ? 2u : 0u);
    static int nchg = 0, nper = 0; static uint32_t lastPer = 0, lastT = 0;
    // 2026-12-16: the old "ecran pos" line had 22 format fields but 18 args,
    // so every value after "lu" was garbage. Now 3 short correct lines.
    const bool changed = (mode != kMode || en != kEn || bak != kBak || vis != kVis ||
                          kIdx2 != kIdx || kG2 != kG || f4c != kEn2 || a54 != kA54 || a1cc != kA1cc ||
                          s134 != kS134 || gfl != kGfl);
    if (changed && nchg < 24) {
        kMode = mode; kEn = en; kBak = bak; kVis = vis; kIdx = kIdx2; kG = kG2;
        kEn2 = f4c; kA54 = a54; kA1cc = a1cc; kS134 = s134; kGfl = gfl;
        ++nchg;
        jp("[ddraw] ecran t=%u ms: scr=%08x vt=%08x cnt=%u/%u mode=%u bak=%08x vis=%08x idx out=%u in=%u cur=%u prev=%u%s",
           (unsigned)tms, scr, vt, cnt, cnt2, mode, bak, vis, outI, inI, cur, prev,
           nchg == 24 ? " (suite muette)" : "");
        jp("[ddraw] ecran f: en=%08x/%08x [4b]=%08x [4c]=%08x [2]=%08x [47]=%08x [48]=%08x [49]=%08x [51]=%u tbl=%08x f=%08x+3c=%08x ptr=%d",
           en, en2, f4b, f4c, f2, f47, f48, f49, tm, tbl, wrap, w3c, ddraw_guest_pointer());
        jp("[ddraw] ecran app: app=%08x [54]=%08x [1cc]=%08x [1d0]=%08x [1d4]=%08x etat=%u/%u zone=(%08x,%08x,%08x,%08x)",
           app, a54, a1cc, a1d0, a1d4, a1b0, a1b4, dw(0x10c), dw(0x110), dw(0x114), dw(0x118));
        jp("[ddraw] ecran m: [0]=%08x [4]=%08x [c]=%08x [58]=%08x [134]=%08x [14c]='%s'",
           s0, s4, sc, s58, s134, nm);
        jp("[ddraw] ecran g: appvt=%08x g=%08x e0=%08x dc=%08x", avt, gfl, ge0, gdc);
    }
    if (lastPer == 0 || (uint32_t)(tms - lastPer) >= 15000u) {
        if (nper < 16) { ++nper; lastPer = tms; lastT = tms;
            uint32_t cx = 0, cy = 0; wx86_get_cursor(&cx, &cy);
            jp("[ddraw] ecran + t=%u ms: mode=%u en=%08x bak=%08x vis=%08x [4c]=%08x idx %u/%u/%u/%u pos=%u,%u curseur=%u,%u app54=%08x 1cc=%08x 1d0=%08x ptr=%d",
               (unsigned)tms, mode, en, bak, vis, f4c, outI, inI, cur, prev, lx, ly, cx, cy, a54, a1cc, a1d0, ddraw_guest_pointer()); }
    }
    (void)lastT;
    // Restore request: in The Age of Kings FUN_0041ae90 runs on WM_PAINT while
    // global 0x03a85e70 (DAT_00585e70) is 1, and calls FUN_0044a540 on the
    // screen object to clear [0x130]. Put the request back while the game
    // wants its own cursor. D2_AOE_CURFIX=0 turns this off.
    static const bool curfix = []{ const char* e = std::getenv("D2_AOE_CURFIX");
        return !(e && e[0] == '0' && e[1] == 0); }();
    static int nfix = 0, nfixOk = 0, nfixKo = 0; static uint32_t lastFix = 0;
    if (curfix) {
        if (nfix > 0 && f4c == 0 && !nfixOk) {
            nfixOk = 1;
            jp("[ddraw] fix curseur: OK [130]=0 ptr=%d essais=%d", ddraw_guest_pointer(), nfix);
        }
        if (f4c == 1 && s0 != 0 && s134 != 0 && a54 != 0 && a1cc != 0 && a1d0 == 0 && gfl == 0) {
            if (nfix < 8 && (lastFix == 0 || (uint32_t)(tms - lastFix) >= 1200u)) {
                lastFix = tms; ++nfix;
                c->write_u32(g_d2base + 0x185e70u, 1u);
                if (nfix == 1 || nfix == 2 || nfix == 8)
                    jp("[ddraw] fix curseur: g=1 essai=%d [130]=1 [0]=%08x [134]=%08x", nfix, s0, s134);
            } else if (nfix >= 8 && !nfixKo) {
                nfixKo = 1;
                jp("[ddraw] fix curseur: echec [130]=1 [0]=%08x [134]=%08x g=%08x [58]=%08x", s0, s134, gfl, s58);
            }
        }
    }
}

#if 0  // legacy AoE-only heap-scan diagnostics (EMPIRES2.EXE); not used for The Age of Kings
// HEAP SCAN (2026-12-16 11:20, after the 10:39 log). Facts of that log:
//  - the screen object of FUN_00507a40 is at 0x077c0e00, above the old scan
//    window, so the cursor probe printed one "hors tas" line and nothing else;
//  - no diam_map object (tables 0x03a50c78 / 0x03a54238 / 0x03a4e288) was
//    found below 0x04b00000: the widget is in the upper heap too;
//  - the two objects with the scroll table B (0x03a52788, 0x03a52948) point to
//    views at x=434.4,y=0.0 and 0,0 that never move while the map scrolls, so
//    they are not the in-game camera. The scene constructor FUN_00463910 sets
//    the table 0x5500e8 (guest 0x03a500e8) and puts x/y at the map centre
//    (FUN_004656c0) through [0x3c]+0x28->+8/+0xc.
// One pass over [0x03900000..0x04b00000] and [0x05000000..0x08500000]
// collects scene objects, scroll controllers (relocated tables A/B:
// 0x03a4f0a0..0x03a4f100, 0x03a51460..0x03a514c0 - the 09:44 "fix" used
// 0x0394f0xx / 0x039514xx, a wrong digit), diam_map widgets and holders of the
// 280x140 surface handle. A second pass finds who holds that image at +0x168.
// Shots at 60, 75, 90, 105 and 120 s. Revert: delete this block and the
// probe_heap call in ddraw_aoe_probe.
// The 11:47 log had 3 C3 lines per heap scan (probe reads of garbage pointers
// from false objects). Every probe read of a guest pointer now checks the
// arena [0x00400000, 0x0f300000) first; an out-of-range pointer is just false.
static bool probe_read(Cpu* c, uint32_t a, void* d, size_t n) {
    if (a < 0x00400000u || a >= 0x0f300000u || n > (size_t)(0x0f300000u - a)) return false;
    return c->read(a, d, n);
}
static bool heap_window(Cpu* c, uint32_t a, uint32_t len, uint8_t* tmp, const uint8_t** p) {
    const uint8_t* h = (const uint8_t*)c->hostptr(a, len);
    if (h) { *p = h; return true; }
    if (c->read(a, tmp, len)) { *p = tmp; return true; }
    return false;
}
static void dump_diam_obj(Cpu* c, const char* tag, uint32_t base) {
    uint8_t b[0x180];
    if (!probe_read(c, base, b, sizeof b)) return;
    auto dw = [&](uint32_t off) { uint32_t v = 0; std::memcpy(&v, b + off, 4); return v; };
    const uint32_t img = dw(0x168);
    jp("[ddraw] heap %s: base=%08x vt=%08x [8]=%08x [1b]=%08x [1c]=%08x [5a]=%08x",
       tag, base, dw(0), dw(0x20), dw(0x6c), dw(0x70), img);
    jp("[ddraw] heap %s: [3e]=%08x [3f]=%08x [4a]=%08x [4b]=%08x [41]=%08x [10]=%08x [e]=%08x [20]=%08x [c]=%08x",
       tag, dw(0xf8), dw(0xfc), dw(0x128), dw(0x12c), dw(0x104), dw(0x40), dw(0x38), dw(0x80), dw(0x30));
    // 11:47 log: [0xfc]/[0x128]/[0x12c] all 0 -> FUN_004f3220 failed. Print the
    // rest of its state ([0xf4] wrapper, [0x130..0x13a] W/H/first/count, [0x13c]
    // ratio, [0x150] view, [0x164] flag) to see how far it got.
    jp("[ddraw] heap %s: f4=%08x [130]=%04x/%04x [134]=%04x [136]=%04x [138]=%04x [13a]=%04x [13c]=%08x [150]=%08x [164]=%08x",
       tag, dw(0xf4), dw(0x130) & 0xffffu, dw(0x132) & 0xffffu, dw(0x134) & 0xffffu,
       dw(0x136) & 0xffffu, dw(0x138) & 0xffffu, dw(0x13a) & 0xffffu, dw(0x13c), dw(0x150), dw(0x164));
    uint8_t ib[0x40];
    if (img && probe_read(c, img, ib, sizeof ib)) {
        uint32_t i0 = 0, i6 = 0, i7 = 0, i3c = 0;
        std::memcpy(&i0, ib, 4); std::memcpy(&i6, ib + 0x18, 4);
        std::memcpy(&i7, ib + 0x1c, 4); std::memcpy(&i3c, ib + 0x3c, 4);
        jp("[ddraw] heap %s: image=%08x [0]=%08x [6]=%d [7]=%d [3c]=%08x", tag, img, i0, (int)i6, (int)i7, i3c);
    }
}
static void probe_heap(Cpu* c, uint32_t tms) {
    // 64 KB blocks, not 1 MB: a hole in the high heap makes a big read fail
    // and the whole block would be skipped silently.
    static const uint32_t kWin[2][2] = { { 0x03900000u, 0x04b00000u }, { 0x05000000u, 0x08500000u } };
    static uint8_t tmp[0x10000];
    uint32_t mva = 0;
    for (Surface& q : g_surf) if (q.alive && q.w == 280 && q.h == 140) mva = q.obj;
    uint32_t app = 0, state = 0; uint8_t sb[4];
    if (c->read(0x03a681d8u, sb, 4)) {
        std::memcpy(&app, sb, 4);
        if (app && c->read(app + 0x1b0u, sb, 4)) std::memcpy(&state, sb, 4);
    }
    uint32_t scene[4], scroll[6], diam[8], held[8];
    int nScene = 0, nScroll = 0, nDiam = 0, nHeld = 0;
    for (int w = 0; w < 2; ++w) {
        const uint32_t lo = kWin[w][0], hi = kWin[w][1];
        for (uint32_t base = lo; base + 0x100u < hi; base += 0x10000u) {
            const uint32_t len = (hi - base < 0x10000u) ? (hi - base) : 0x10000u;
            const uint8_t* p = nullptr;
            if (!heap_window(c, base, len, tmp, &p)) continue;
            for (uint32_t off = 0; off + 4u <= len; off += 4u) {
                uint32_t v; std::memcpy(&v, p + off, 4);
                if (v == 0x03a500e8u) { if (nScene < 4) scene[nScene++] = base + off; }
                else if ((v >= 0x03a4f0a0u && v <= 0x03a4f100u) || (v >= 0x03a51460u && v <= 0x03a514c0u) ||
                         (v >= 0x54f0a0u && v <= 0x54f100u) || (v >= 0x551460u && v <= 0x5514c0u)) {
                    if (nScroll < 6 && base + off >= 0x03a50000u) scroll[nScroll++] = base + off; }
                else if (v == 0x03a50c78u || v == 0x03a54238u || v == 0x03a4e288u) {
                    if (nDiam < 8) diam[nDiam++] = base + off; }
                else if (mva && v == mva) { if (nHeld < 8) held[nHeld++] = base + off; }
            }
        }
    }
    jp("[ddraw] heap t=%u ms: scene=%d scroll=%d diam=%d surf=%08x images=%d etat=%u",
       (unsigned)tms, nScene, nScroll, nDiam, mva, nHeld, state);
    for (int i = 0; i < nScene; ++i) {
        uint8_t b[0x160];
        if (!c->read(scene[i], b, sizeof b)) continue;
        auto dw = [&](uint32_t off) { uint32_t v = 0; std::memcpy(&v, b + off, 4); return v; };
        float vx = 0.f, vy = 0.f;
        std::memcpy(&vx, b + 0x114, 4); std::memcpy(&vy, b + 0x118, 4);
        uint32_t map = dw(0x3c), p1 = 0, mw = 0, mh = 0; uint8_t x[4];
        if (probe_read(c, map + 0x28u, x, 4)) {
            std::memcpy(&p1, x, 4);
            if (p1 >= 0x00400000u) {
                if (probe_read(c, p1 + 8u, x, 4)) std::memcpy(&mw, x, 4);
                if (probe_read(c, p1 + 0xcu, x, 4)) std::memcpy(&mh, x, 4);
            }
        }
        jp("[ddraw] heap scene: obj=%08x x=%.1f y=%.1f carte=%ux%u map=%08x [10]=%08x [14]=%08x [30]=%08x [8]=%08x",
           scene[i], (double)vx, (double)vy, mw, mh, map, dw(0x40), dw(0x50), dw(0xc0), dw(0x20));
    }
    for (int i = 0; i < nScroll; ++i) {
        uint8_t b[0x160];
        if (!probe_read(c, scroll[i], b, sizeof b)) continue;
        uint32_t view = 0; std::memcpy(&view, b + 0x100, 4);
        if (view < 0x00400000u || view >= 0x0f300000u) continue;
        uint8_t f[8];
        if (!probe_read(c, view + 0x114u, f, 8)) continue;
        float vx = 0.f, vy = 0.f; std::memcpy(&vx, f, 4); std::memcpy(&vy, f + 4, 4);
        if (!(vx >= 0.f && vx < 20000.f) || !(vy >= 0.f && vy < 20000.f)) continue;
        uint32_t gx = 0, gy = 0; wx86_get_cursor(&gx, &gy);
        // 2026-12-16: obj is the view widget (FUN_004b4b10 in its table):
        // [0x20]=surface, [0xfc]=?, [0x100]=camera (the x/y object). Its draw
        // clears the surface when [0xfc]==0 or [0x100]==0. Print both + the
        // camera's map size chain.
        uint32_t vt = 0, s20 = 0, ffc = 0;
        std::memcpy(&vt, b, 4); std::memcpy(&s20, b + 0x20, 4); std::memcpy(&ffc, b + 0xfc, 4);
        jp("[ddraw] heap vue: obj=%08x vt=%08x [20]=%08x [fc]=%08x vue=%08x x=%.1f y=%.1f etat=%u curseur=%u,%u",
           scroll[i], vt, s20, ffc, view, (double)vx, (double)vy, state, gx, gy);
        // 11:47 log: the [0xfc] gate passes, so view::draw (FUN_00509b60)
        // runs. Its dirty check compares the four words at +0x126..+0x12c
        // (old rect) after FUN_0050a300; if byte [+0x142]==1 and they did not
        // change it returns at 0x50a248 (no redraw). Print rect, [+0x130],
        // [+0x134] and [+0x142].
        uint16_t r126 = 0, r128 = 0, r12a = 0, r12c = 0;
        std::memcpy(&r126, b + 0x126, 2); std::memcpy(&r128, b + 0x128, 2);
        std::memcpy(&r12a, b + 0x12a, 2); std::memcpy(&r12c, b + 0x12c, 2);
        int32_t v130 = 0, v134 = 0; std::memcpy(&v130, b + 0x130, 4); std::memcpy(&v134, b + 0x134, 4);
        jp("[ddraw] heap vue2: [126..12c]=%u,%u,%u,%u [130]=%d,%d [142]=%u",
           r126, r128, r12a, r12c, (int)v130, (int)v134, (unsigned)b[0x142]);
        uint8_t vb[0x40];
        if (probe_read(c, view, vb, sizeof vb)) {
            uint32_t vvt = 0, wrap = 0, mobj = 0, vw = 0, vh = 0;
            std::memcpy(&vvt, vb, 4); std::memcpy(&wrap, vb + 0x3c, 4);
            uint8_t x[4];
            if (probe_read(c, wrap + 0x28u, x, 4)) {
                std::memcpy(&mobj, x, 4);
                if (mobj >= 0x00400000u) {
                    if (probe_read(c, mobj + 8u, x, 4)) std::memcpy(&vw, x, 4);
                    if (probe_read(c, mobj + 0xcu, x, 4)) std::memcpy(&vh, x, 4);
                }
            }
            uint32_t f130 = 0;
            if (probe_read(c, view + 0x130u, x, 4)) std::memcpy(&f130, x, 4);
            jp("[ddraw] heap carte: vuevt=%08x r=%08x map=%08x W=%u H=%u [130]=%08x",
               vvt, wrap, mobj, vw, vh, f130);
        }
    }
    for (int i = 0; i < nDiam; ++i) dump_diam_obj(c, "diam", diam[i]);
    for (int i = 0; i < nHeld; ++i) {
        if (held[i] < 0x3cu) continue;
        const uint32_t img = held[i] - 0x3cu;
        uint8_t ib[0x40];
        if (probe_read(c, img, ib, 0x40)) {
            uint32_t i0 = 0, i6 = 0, i7 = 0, i3c = 0;
            std::memcpy(&i0, ib, 4); std::memcpy(&i6, ib + 0x18, 4);
            std::memcpy(&i7, ib + 0x1c, 4); std::memcpy(&i3c, ib + 0x3c, 4);
            jp("[ddraw] heap image: img=%08x [0]=%08x [6]=%d [7]=%d [3c]=%08x", img, i0, (int)i6, (int)i7, i3c);
        }
        int nh = 0;
        for (int w = 0; w < 2 && nh < 4; ++w) {
            const uint32_t lo = kWin[w][0], hi = kWin[w][1];
            for (uint32_t base = lo; base + 0x100u < hi && nh < 4; base += 0x10000u) {
                const uint32_t len = (hi - base < 0x10000u) ? (hi - base) : 0x10000u;
                const uint8_t* p = nullptr;
                if (!heap_window(c, base, len, tmp, &p)) continue;
                for (uint32_t off = 0; off + 4u <= len; off += 4u) {
                    uint32_t v; std::memcpy(&v, p + off, 4);
                    if (v != img) continue;
                    const uint32_t a = base + off;
                    if (a < 0x168u) continue;
                    ++nh;
                    dump_diam_obj(c, "img+168", a - 0x168u);
                    if (nh >= 4) break;
                }
            }
        }
    }
}
#endif  // legacy AoE-only heap-scan diagnostics

void present_surface(Surface& s) {
    if (!g_ops.present || !s.px) return;
    const uint8_t* pal = nullptr;
    const uint8_t* palDD = nullptr;   // the GUEST's own table, even when the GDI one is shown
    int nzDDseen = -1;      // valid entries of the GUEST's own table, -1 = none
    int pal_src  = 0;       // 0 = none, 1 = the DDraw table, 2 = the GDI table
    bool nopal_black = false; // true = showing the guest's own black out, no pal_hold
    if (s.bpp == 8) {
        Palette* p = pal_of(*g_cpu, s.pal ? s.pal : g_devPal);
        // A device palette exists as soon as the guest CREATES one, even if it
        // never calls SetPalette. EMPIRES creates one (21 s) and never binds it:
        // the table stayed null, so the whole 800x600 frame was presented with
        // no colours at all -- the black screen, on a frame that WAS delivered.
        // A real adapter always has a palette selected, so fall back to the most
        // recent live one instead of presenting nothing.
        if (!p) {
            // "The most recent palette" was an arbitrary pick: AOE creates extra
            // palettes for its own UI, so the newest object is not the screen's
            // table. On a real adapter the table selected before any SetPalette
            // is the one built with the device, i.e. the FIRST one created.
            for (size_t i = 0; i < g_pal.size(); ++i)
                if (g_pal[i].alive) { p = &g_pal[i]; break; }
            if (p) { static int pn = 0; if (pn++ < 1)
                jp("[ddraw] palette 0x%08x utilisee par defaut (SetPalette jamais appele)", p->obj); }
        }
        if (p) {
            // A table with at most ONE non-zero entry carries no colour: that is
            // the guest's own "no palette" table (all black, index 255 white,
            // built by FUN_0052b8f0 when it is handed a null HPALETTE). EMPIRES
            // installs exactly that after every intro video and then paints the
            // menu with it, so the screen stayed black while a real 256-entry
            // palette sat in the GDI table. Prefer the GDI table in that case.
            // D2_PAL_GDIFALLBACK=0 restores "the bound palette always wins".
            static const bool gdi_fallback = []{
                const char* v = std::getenv("D2_PAL_GDIFALLBACK");
                return !(v && *v && v[0] == '0'); }();
            const int nzDD  = pal_count(p->e);
            nzDDseen = nzDD; palDD = p->e;
            const int nzGDI = g_gdiDevPalOn ? pal_count(g_gdiDevPal) : 0;
            // A PARTIAL DDraw table is the "psychedelic" screen: the 2026-12-09
            // run presents DDraw=79/256, 143/256 and 148/256 while the menu is
            // up, and pal_hold() then fills 176/112/107 holes from an older
            // table -- one screen painted with two palettes at once. A real
            // adapter shows a single 256-entry table. When the guest's own GDI
            // table is complete, prefer it over a mixture. D2_PAL_GDIPREF=0
            // restores "the bound DDraw table always wins".
            static const bool gdi_pref = []{
                const char* v = std::getenv("D2_PAL_GDIPREF");
                return !(v && *v && v[0] == '0'); }();
            // 253, not 192: a PARTIAL table is not "complete enough". The
            // 2026-12-10 log presents 800x600 with DDraw=223/256 (e16=d01d77,
            // e128=ec0e81) and later 195/256 (e16=000000) while a complete GDI
            // table sits beside it -- those 33 and 61 empty entries are the
            // psychedelic screen the player reported. A real adapter shows ONE
            // complete table, so prefer whichever one is complete.
            //
            // 2026-12-17 (13:16 log, build 0.2.3+54a7603f7679): the black out
            // table (nz<=1: FUN_0052b8f0(NULL), index 255 white) is a screen
            // fade, not a missing palette. During the fade to the Random Map
            // (43-51 s) the GDI mirror still held the Single Player palette
            // 88100002 (56=622602 70=733310), so the loading screen and the
            // first map frames showed brown; at Quit (166 s) and Close (183 s)
            // the freshly created menu palette was put on the old frame. On a
            // real adapter the table is the guest's own black out until it
            // sets the next one (SetEntries -> present_primary). Show the
            // DDraw table as-is for the first 8 presents of a black out, then
            // fall back to the GDI table as before so a table that never
            // completes cannot leave the display black for good.
            // D2_PAL_NOPAL=0 restores "any DDraw table below 253 uses GDI".
            static const bool nopal_on = []{
                const char* v = std::getenv("D2_PAL_NOPAL");
                return !(v && *v && v[0] == '0'); }();
            static int nopal_n = 0;             // presents seen in this black out
            if (nzDD > 1) nopal_n = 0;
            const bool nopal_show = nopal_on && nzDD <= 1 && nopal_n < 8;
            if (nzDD <= 1) ++nopal_n;
            if (nopal_show) {
                static int ps = 0; if (ps < 4 && nopal_n == 1) { ++ps;
                    jp("[ddraw] table sans couleur du jeu (nz=%d): affichee telle quelle %d image(s) (D2_PAL_NOPAL=0 pour l'ancien repli GDI)",
                       nzDD, 8); }
            }
            if (!nopal_show &&
                (nzDD < 253 && gdi_pref ? (nzGDI >= 192) : (nzDD <= 1)) &&
                gdi_fallback && g_gdiDevPalOn) {
                pal = g_gdiDevPal; pal_src = 2;
                static int pf = 0; if (pf++ < 3)
                    jp("[ddraw] palette DDraw incomplete (nz=%d) -> table GDI complete (nz=%d)", nzDD, nzGDI);
                pal_log_state(2, nzDD, nzGDI);
            } else {
                pal = p->e; pal_src = 1;
                nopal_black = nopal_show;
                pal_log_state(1, nzDD, nzGDI);
            }
        }
        else if (g_gdiDevPalOn) {
            pal = g_gdiDevPal; pal_src = 2;
            pal_log_state(2, 0, pal_count(g_gdiDevPal));
            static int pg = 0; if (pg++ < 1)
                jp("[ddraw] present 8bpp: palette GDI utilisee (aucune palette DDraw)"); }
        // A palettized surface with no palette still presents: the presenter
        // then reuses the staging slot's last table, which shows the frame's
        // shapes in stale colours. Saying so once beats a screenshot that
        // looks like a palette bug in the shim.
        else { static int pw = 0; if (pw++ < 2) jp("[ddraw] Flip 8bpp SANS palette (SetPalette jamais appele)"); }
    }
    // B7: fill the holes of a partial table from the last complete one.
    // Never on the guest's own black out table: filling its 255 holes would
    // show the previous palette's colours on a frame the game wants black.
    if (pal && !nopal_black) {
        static int lastFilled = -1;
        int filled = 0;
        const uint8_t* held = pal_hold(pal, pal_count(pal), &filled);
        if (held != pal) pal = held;
        if (filled != lastFilled) {
            lastFilled = filled;
            if (filled)
                jp("[ddraw] palette retenue: %d entree(s) reprises de la derniere table complete (D2_PAL_HOLD=0 pour couper)",
                   filled);
        }
    }
    // A frame presented while the guest is still rewriting its own 256-entry
    // table cannot show the right colours: part of that table still belongs to
    // the previous screen. That is the brief psychedelic flash the player
    // reported when the main menu gives way to the Single Player screen (log
    // 2026-12-10: DDraw=223/256, then 1/256, two seconds apart). ONE frame of
    // such a rewrite is held back, so the display keeps the previous image
    // until the table is whole again; the next one presents whatever arrives,
    // so a table that never completes cannot freeze the display.
    // D2_PAL_SKIP=0 restores "present every frame".
    {
        static const bool on = []{ const char* e = std::getenv("D2_PAL_SKIP");
                                   return !(e && *e && e[0] == '0'); }();
        static int held = 0;            // 1 = one frame already held for this rewrite
        static int said = 0;
        // pal_src == 2 means the frame is painted with the COMPLETE GDI table:
        // the guest's own half-written DDraw table is not used for a single
        // pixel, so there is no mixed palette to hold a frame for. The
        // 2026-12-11 log drops exactly that frame -- `palette ecran:
        // source=GDI entrees DDraw=1/256 GDI=255/256` then `1 image retenue`
        // two seconds after the menu text was drawn -- and the guest goes idle
        // straight after, so the display keeps the previous (blank) image for
        // the rest of the run. That is the black screen.
        if (nzDDseen < 0 || nzDDseen >= 192 || pal_src == 2 || nzDDseen <= 1) held = 0;
        else if (on && !held) {
            held = 1;
            if (said++ < 3)
                jp("[ddraw] table en cours d'ecriture (nz=%d) : 1 image retenue (D2_PAL_SKIP=0 pour couper)",
                   nzDDseen);
            return;
        }
    }
    const uint32_t n = (uint32_t)s.pitch * (uint32_t)s.h;
    const uint8_t* px = (const uint8_t*)g_cpu->hostptr(s.px, n);
    if (!px) {
        static int w = 0;
        if (w++ < 2) jp("[ddraw] Flip: pixels illisibles via hostptr (0x%08x, %u o)", s.px, n);
        return;
    }
    // Present churn: 117 sampled bytes against the previous PRESENTED frame.
    {
        static const bool on = []{ const char* e = std::getenv("D2_PRESENTSTAT");
                                   return !(e && e[0] == '0' && e[1] == 0); }();
        if (on && n) {
            const uint32_t stepb = n / 4096u ? n / 4096u : 1u;
            uint8_t sig[4096]; int k = 0; bool allz = true;
            for (uint32_t i = 0; i < n && k < 4096; i += stepb) { sig[k] = px[i]; if (sig[k]) allz = false; ++k; }
            if (k && allz) ++g_presBlack;                 // a black picture reached the display
            if (k == g_presSigN && std::memcmp(sig, g_presSig, (size_t)k) == 0) ++g_presSame;
            if (k && k == g_presSigN) {                   // how much moved since the last present
                int diff = 0;
                for (int si = 0; si < k; ++si) if (sig[si] != g_presSig[si]) ++diff;
                if (diff) { if (diff * 10 >= k * 6) ++g_presFull; else ++g_presPart; }
            }
            std::memcpy(g_presSig, sig, (size_t)k); g_presSigN = k;
            ++g_presN;
        }
    }
    // TEMPS (ecran noir AOE 800x600x8): ce que la surface contient vraiment au
    // moment ou on la presente, et ce que la table 8bpp porte. Sans cela,
    // "present" ne distingue pas une image noire d'une image correcte envoyee
    // avec une palette vide -- et une palette vide est invisible quand le
    // repli sur la derniere palette vivante a reussi. 6 lignes, echantillonnage
    // 1 octet sur 97 (aucun parcours complet).
    // Revert: supprimer ce bloc.
    // Full scan, not "1 byte in 97": a menu that paints a small region on a
    // black background reads non-nuls=0 with a sparse sample even when the
    // image IS there (2026-12-11 log: every present said 0 while the guest had
    // just drawn the menu text). 480 KB per line, 6 lines, once per present.
    { static int pn=0; if(pn<6){ ++pn;
        uint32_t nz=0, first=0xFFFFFFFFu, last=0;
        for(uint32_t i=0;i<n;++i) if(px[i]) { if(!nz) first=i; last=i; ++nz; }
        char m[320]; size_t o=0;
        o+=(size_t)std::snprintf(m+o,sizeof m-o,"[ddraw] present #%d %dx%dx%d pitch=%u octets=%u non-nuls=%u premier=%u dernier=%u",
                                 pn,s.w,s.h,s.bpp,s.pitch,n,nz,first,last);
        if(pal){ for(int e=0;e<4;e++) o+=(size_t)std::snprintf(m+o,sizeof m-o," pal%d=%02x%02x%02x",
                     e,pal[e*4+2],pal[e*4+1],pal[e*4+0]); }   // P4: R,G,B out of B,G,R,0
        else o+=(size_t)std::snprintf(m+o,sizeof m-o," pal=AUCUNE");
        jp("%s",m); } }
    // IN-GAME PROBE (black map, 2026-12-11). "present #N" above stops after six
    // frames, and all six in the 251 s run are menus (27-46 s). One sampled
    // line every 5 s of presenting says whether the frame the player is
    // looking at carries an image at all: a black map with a visible HUD reads
    // a high share of index 0. 1 byte in 97, 12 lines.
    if (g_ops.tick_ms) {
        const uint32_t nowMs = g_ops.tick_ms(*g_cpu);
        static uint32_t lastMs = 0; static int lines = 0;
        if (nowMs && lastMs && (uint32_t)(nowMs - lastMs) >= 5000u && lines < 12) {
            ++lines;
            uint32_t nz = 0, tot = 0;
            for (uint32_t i = 0; i < n; i += 97u) { ++tot; if (px[i]) ++nz; }
            char m[192];
            std::snprintf(m, sizeof m,
                "[ddraw] in-game present t=%ums %dx%d: echantillons non nuls=%u/%u",
                (unsigned)nowMs, s.w, s.h, nz, tot);
            jp("%s", m);
            mini_probe_once(nowMs);
            // MAP BAND COLOURS (black map, 2026-12-11). The in-game frames are
            // full of non-zero indices, so the black comes from the TABLE, not
            // from missing pixels. This names the most common index of the map
            // band (middle third of the screen) and the colour it gets from the
            // table ON SCREEN and from the guest's own DDraw table: if only one
            // of them is a terrain colour, the choice of table is the black map.
            static uint32_t mlines = 0;
            if (pal && palDD && palDD != pal && s.bpp == 8 && mlines < 8) {
                ++mlines;
                static uint32_t hist[256];
                std::memset(hist, 0, sizeof hist);
                const uint32_t ya = (uint32_t)s.h / 3u, yb = (2u * (uint32_t)s.h) / 3u;
                for (uint32_t y = ya; y < yb; ++y) {
                    const uint8_t* row = px + (size_t)y * s.pitch;
                    for (uint32_t x = 0; x < (uint32_t)s.w; x += 5u) ++hist[row[x]];
                }
                uint32_t ia = 0, ib = 1;
                for (uint32_t i = 1; i < 256; ++i) if (hist[i] > hist[ia]) ia = i;
                if (ib == ia) ib = (ia + 1) & 255u;
                for (uint32_t i = 0; i < 256; ++i) if (i != ia && hist[i] > hist[ib]) ib = i;
                char mb[256];
                std::snprintf(mb, sizeof mb,
                    "[ddraw] carte %dx%d: idx%d ecran=%02x%02x%02x ddraw=%02x%02x%02x n=%u | idx%d ecran=%02x%02x%02x ddraw=%02x%02x%02x n=%u",
                    s.w, s.h, (int)ia,
                    pal[ia*4+2], pal[ia*4+1], pal[ia*4+0],
                    palDD[ia*4+2], palDD[ia*4+1], palDD[ia*4+0], hist[ia],
                    (int)ib,
                    pal[ib*4+2], pal[ib*4+1], pal[ib*4+0],
                    palDD[ib*4+2], palDD[ib*4+1], palDD[ib*4+0], hist[ib]);
                jp("%s", mb);
            }
        }
        if (nowMs) lastMs = nowMs;
    }
    // PALETTE SUMMARY (ecran noir 800x600x8). Entries 0..3 are BLACK in AOE's
    // own table, so "pal0..pal3=000000" above cannot tell an empty table from a
    // good one -- present #5/#6 read exactly that on a frame whose pixels were
    // all non-zero. What separates the two is how MANY of the 256 entries are
    // non-zero, what the middle of the table holds, and whether the pixels the
    // frame actually uses land on a populated entry. One line per distinct
    // palette state, 10 lines maximum.
    // Revert: delete this block.
    if (pal) {
        static uint32_t lastNz = 0xFFFFFFFFu; static int pl = 0;
        uint32_t nzE = 0;
        for (int e = 0; e < 256; ++e)
            if (pal[e*4+0] || pal[e*4+1] || pal[e*4+2]) ++nzE;
        if (nzE != lastNz && pl < 10) {
            lastNz = nzE; ++pl;
            uint32_t z = 0, t = 0;
            for (uint32_t i = 0; i < n; i += 97u) { ++t; if (!px[i]) ++z; }
            char m[320];
            std::snprintf(m, sizeof m,
                "[ddraw] palette %dx%d: entrees non nulles=%u/256 e16=%02x%02x%02x e64=%02x%02x%02x e128=%02x%02x%02x e255=%02x%02x%02x pixels-index0=%u/%u",
                s.w, s.h, nzE,
                pal[16*4+2],pal[16*4+1],pal[16*4+0],
                pal[64*4+2],pal[64*4+1],pal[64*4+0],
                pal[128*4+2],pal[128*4+1],pal[128*4+0],
                pal[255*4+2],pal[255*4+1],pal[255*4+0],
                z, t);
            jp("%s", m);
        }
    }
    // Palette actually shown (2026-12-17, random-map tooltip/menu): print
    // entries 0x56 / 0x70 / 0xff and the source once per change (16 max), so
    // an ink index chosen for GDI text can be compared with what the frame
    // really displays.
    if (s.bpp == 8 && pal) {
        static uint32_t lastKey = 0; static int nlog = 0;
        const uint32_t e56 = ((uint32_t)pal[0x56*4+2] << 16) | ((uint32_t)pal[0x56*4+1] << 8) | pal[0x56*4+0];
        const uint32_t e70 = ((uint32_t)pal[0x70*4+2] << 16) | ((uint32_t)pal[0x70*4+1] << 8) | pal[0x70*4+0];
        const uint32_t eff = ((uint32_t)pal[0xff*4+2] << 16) | ((uint32_t)pal[0xff*4+1] << 8) | pal[0xff*4+0];
        const uint32_t key = ((uint32_t)pal_src << 28) ^ (e56 << 16) ^ (e70 << 4) ^ eff;
        if (nlog < 40 && key != lastKey) { lastKey = key; ++nlog; char m[176];
            std::snprintf(m, sizeof m, "[ddraw] palette presentee: source=%d 56=%06x 70=%06x ff=%06x nz=%d", pal_src, e56, e70, eff, pal_count(pal));
            jp("%s", m); }
    }
    if (s.bpp == 8 && pal) { std::memcpy(g_lastPal, pal, 1024); g_lastPalOn = 1; }
    else g_lastPalOn = 0;
    // INK WATCH: what each index the text drawer used looks like in the table
    // this frame is shown with. `map` is the entry the drawer saw, `image` the
    // one the player gets. 12 notes, so at most 12 lines in a whole run.
    { static int shown = 0;
      for (int i = 0; i < g_inkN && shown < 12; ++i) {
          if (g_ink[i].idx < 0 || !pal) continue;
          const uint8_t* q = pal + (size_t)g_ink[i].idx * 4;
          const uint8_t* m = g_mapPalOn ? g_mapPal + (size_t)g_ink[i].idx * 4 : nullptr;
          // The first six always print (so "no line" never means "the probe did
          // not run"); after that only an entry that MOVED between the draw and
          // the frame, which is the fault this measures.
          const bool moved = m && (m[0] != q[0] || m[1] != q[1] || m[2] != q[2]);
          if (!moved && shown >= 6) continue;
          ++shown;
          char im[200];
          if (m) std::snprintf(im, sizeof im,
              "[ddraw] encre: demande=%06x idx=%d map=%02x%02x%02x image=%02x%02x%02x table=%d/256",
              (unsigned)g_ink[i].ref, g_ink[i].idx, m[2], m[1], m[0],
              q[2], q[1], q[0], pal_count(pal));
          else std::snprintf(im, sizeof im,
              "[ddraw] encre: demande=%06x idx=%d image=%02x%02x%02x table=%d/256",
              (unsigned)g_ink[i].ref, g_ink[i].idx, q[2], q[1], q[0], pal_count(pal));
          jp("%s", im);
      } }
    // REPRISE APRES UNE PAUSE. The full red screen reported on 2026-12-10
    // (after OK on the campaign screen) happens exactly when the game passes
    // from one screen to the next, and the diagnostic blocks above are capped
    // at the FIRST few frames: the log then says nothing at all about that
    // step. A frame presented >= 5 s after the previous one writes one line
    // with the table in use and the most frequent pixel indices resolved to
    // RGB, so "red screen" can be told from "red palette" and from "red
    // image" without guessing from a photograph. Sampling every 97th byte, 12
    // lines maximum. Revert: delete this block.
    {
        const uint32_t nowMs = g_ops.tick_ms ? g_ops.tick_ms(*g_cpu) : 0;
        static uint32_t lastMs = 0; static int lines = 0;
        if (nowMs && lastMs && (uint32_t)(nowMs - lastMs) >= 5000u && lines < 12) {
            ++lines;
            uint32_t idx[4] = {0,0,0,0}, cnt[4] = {0,0,0,0};
            for (uint32_t i = 0; i < n; i += 97u) {
                const uint32_t v = px[i];
                int k = 0;
                for (; k < 4; ++k) if (cnt[k] && idx[k] == v) break;
                if (k == 4) {                       // replace the weakest of the four
                    int w2 = 0;
                    for (int j = 1; j < 4; ++j) if (cnt[j] < cnt[w2]) w2 = j;
                    k = w2; idx[k] = v; cnt[k] = 0;
                }
                ++cnt[k];
            }
            char m[300]; size_t o = 0;
            o += (size_t)std::snprintf(m + o, sizeof m - o,
                     "[ddraw] reprise apres %u ms: %dx%dx%d palette=%s nz=%d",
                     (unsigned)(nowMs - lastMs), s.w, s.h, s.bpp,
                     pal ? "oui" : "AUCUNE", pal ? pal_count(pal) : 0);
            for (int k = 0; k < 4 && o + 40 < sizeof m; ++k) {
                if (!cnt[k]) continue;
                if (pal)
                    o += (size_t)std::snprintf(m + o, sizeof m - o,
                             " idx%u=%u(%02x%02x%02x x%u)", (unsigned)k, (unsigned)idx[k],
                             pal[idx[k] * 4 + 2], pal[idx[k] * 4 + 1], pal[idx[k] * 4 + 0],
                             (unsigned)cnt[k]);
                else
                    o += (size_t)std::snprintf(m + o, sizeof m - o,
                             " idx%u=%u(x%u)", (unsigned)k, (unsigned)idx[k], (unsigned)cnt[k]);
            }
            jp("%s", m);
        }
        if (nowMs) lastMs = nowMs;
    }
    g_ops.present(px, s.w, s.h, s.bpp, pal);
    ++g_flips;
}

// ---- D2_DDPRESENT: present writes the guest made to the primary ------------
// EMPIRES paints on the surfaces it created and never calls Flip (a whole
// console run has no `[ddraw] Flip` line, in either the success or the
// E_NOTIMPL form), so present_surface() above was unreachable and the display
// stayed black: on Windows those pixels appear as soon as they are written.
// Default ON -- a guest whose only presenter is this file would otherwise show
// nothing at all. D2_DDPRESENT=0 restores the Flip-only behaviour for an A/B.
bool present_on_write() {
    static int v = -1;
    if (v < 0) {
        const char* e = std::getenv("D2_DDPRESENT");
        v = (e && *e && std::strcmp(e, "0") == 0) ? 0 : 1;
    }
    return v != 0;
}

// At most one presented frame per ~16 ms: a menu is blitted in dozens of small
// pieces and every present is a full Vita frame submit. The clock is the
// guest's own (g_ops.tick_ms), the same one Flip pacing uses; when it is not
// available the write still presents (correctness before pacing).
// D2_FRAMEONWRITE: run the host's frame boundary (g_ops.on_frame) on the
// WRITE path too, not only on Flip. EMPIRES never calls Flip -- it blits to the
// primary -- so with the Flip-only hook nothing that the consumer hangs off
// on_frame ever runs for that guest: no watchdog frame count (`traps:
// images=` stayed 0 in the 2026-12-11 run), no per-frame profile, no audio
// pump, no input tick. AOE's frame boundary IS the primary write.
// Default 0: a guest that both blits and flips would otherwise tick twice per
// frame, so the shipped behaviour does not change until asked.
bool frameonwrite_on() {
    static int v = -1;
    if (v < 0) { const char* e = getenv("D2_FRAMEONWRITE"); v = (e && *e && strcmp(e, "0")) ? 1 : 0; }
    return v != 0;
}
// Guest ms of the latest write to the primary, of the first write of the batch
// that is not presented yet, and whether such a batch exists.
static uint32_t g_wrLast = 0, g_wrHead = 0;
static bool     g_wrDirty = false;
// A batch is CLOSED when the guest writes nothing for this many ms. Presenting
// every write of a batch is what put half-drawn frames on the screen: the
// 2026-12-13 shots show one sprite painted twice at two offsets and a staircase
// of half-drawn tiles. D2_PRESENTQUIET=0 restores "present on every write".
static int present_quiet_ms() {
    static int v = -1;
    if (v < 0) { const char* e = getenv("D2_PRESENTQUIET"); v = e ? atoi(e) : 6; if (v < 0) v = 0; }
    return v;
}
// A batch never runs longer than this without a present, so a guest that keeps
// writing still shows a picture. 40 ms = 25 presents/s at most.
static const uint32_t kPresentCapMs = 40u;
// D2_PRESENTBOUNDARY (default 1): the guest's message pump decides when a
// frame is shown (ddraw_present_boundary below). The timer then steps back to a
// FAILSAFE, so a guest that never empties its queue cannot freeze the screen.
static bool boundary_on() {
    static const int v = []{ const char* e = getenv("D2_PRESENTBOUNDARY");
                             return !(e && e[0] == '0' && e[1] == 0); }();
    return v != 0;
}
// Judged on the stamps of the PREVIOUS write, never on this one: a write inside
// a batch must not present the batch it belongs to.
static bool prim_batch_due(Cpu& c) {
    if (!g_wrDirty) return false;
    const uint32_t now = g_ops.tick_ms ? g_ops.tick_ms(c) : 0;
    if (!now) return true;                       // no clock: never hold a frame back
    if (boundary_on()) return (uint32_t)(now - g_wrHead) >= 80u;   // failsafe only
    return (uint32_t)(now - g_wrLast) >= (uint32_t)present_quiet_ms()
        || (uint32_t)(now - g_wrHead) >= kPresentCapMs;
}
// How many presents were forced by the guest's own frame boundary (the message
// pump going empty, see ddraw_present_boundary). Printed with "present=".
static unsigned long long g_preBnd = 0;
static bool prim_flush(Cpu& c, Surface& s) {
    if (!present_on_write() || !g_ops.present) return false;
    const uint32_t now = g_ops.tick_ms ? g_ops.tick_ms(c) : 0;
    static uint32_t last = 0;
    if (now && last && (uint32_t)(now - last) < 16u) return false;     // <= ~60/s
    if (now) last = now;
    g_wrDirty = false; g_wrHead = now;
    present_surface(s);
    // TEMP diag (delete with the edit): the 2026-12-12 run set
    // D2_FRAMEONWRITE=1 and still logged no `rendu:` line and `images=0`, so
    // the hook did not run. Two candidates: the flag read, or an empty
    // on_frame. One line names which.
    { static int said = 0; if (said < 4) { ++said;
        char m[128];
        std::snprintf(m, sizeof m, "[ddraw] primaire->present #%d frameonwrite=%d on_frame=%d",
                      said, (int)frameonwrite_on(), (int)(g_ops.on_frame ? 1 : 0));
        jp("%s", m); } }
    if (frameonwrite_on() && g_ops.on_frame) g_ops.on_frame(c);
    return true;
}
static void surf_dump_if_armed(Cpu& c);      // defined with the surface dump below
void present_primary(Cpu& c, Surface& s) {
    surf_dump_if_armed(c);
    if (!present_on_write() || !g_ops.present) return;
    const uint32_t now = g_ops.tick_ms ? g_ops.tick_ms(c) : 0;
    const bool due = prim_batch_due(c);          // the PREVIOUS write decides
    if (!g_wrDirty) g_wrHead = now;
    g_wrLast = now; g_wrDirty = true;
    if (!due) return;
    prim_flush(c, s);
}
// The guest can write its LAST batch and then present nothing for the rest of
// the run (EMPIRES' name screen: 40 s of timers, no frame). The port's input
// tick runs on the guest thread whenever the guest pumps a message, so it is
// the clock that closes that last batch. Called from d2vita_input_tick
// (src/platform/vita_present.cpp); a no-op when no write is pending.
extern "C" int ddraw_present_quiet(Cpu* c) {
    if (!c || !g_primary) return 0;
    Surface* s = surf_of(*c, g_primary);
    if (!s || !prim_batch_due(*c)) return 0;
    prim_flush(*c, *s);
    return 1;
}

// GUEST FRAME BOUNDARY (2026-12-14: "still getting screen smearing in game").
// The 12:05 run measures what the old pacing does: in game the guest writes the
// primary 90 times a second (primaire=903/10 s) and up to 432 times a second
// while the map scrolls (primaire=4327/10 s), while the port presents 41 times a
// second. Those presents are decided by a TIMER (6 ms of quiet, else a 40 ms
// cap), never by the guest. So when a frame is composed from eleven tile blits
// spread over ~25 ms, the timer stops the composition in the middle and hands
// the display the top half of the new view over the bottom half of the old one.
// That is the smear, and it shows up exactly when many tiles change: scrolling.
//
// The guest does have a frame boundary, and the port already sits on it: while
// EMPIRES waits in GetMessageA (queue empty) it has finished the frame. The
// input tick runs there (win32_shims_user32_d2.cpp). This entry point presents
// whatever the guest has written AT THAT POINT, and nothing else has to guess.
// The 16 ms limiter inside prim_flush still applies. D2_PRESENTBOUNDARY=0
// restores the timer-only pacing.
// AOE IN-GAME PROBE (2026-12-15). mini_probe_once above runs from the
// presenting path that STOPS when the game screen starts (no `in-game
// present` line after 80 s in the 18:56 log), so it only ever saw the menu
// state at 18 s. This one is called from the input tick, which runs on every
// guest frame. Five lines, 20 s apart, from 85 s:
//  - every object whose +0x168 holds the 280x140 minimap image: base, vtable,
//    [0x6c] and [0x70] (the two gates of FUN_004f3ab0), [0x20];
//  - the view pointer (object+0x100, param_1[0x40] of FUN_004b2e00) and the
//    two floats at view+0x114 / +0x118: the view position the edge scroll
//    moves. If they change while the pointer rests at 573,474 the scroll is
//    real and measured; if they do not, the screen is simply black.
//  - how many sampled bytes are non-zero in the 280x140 minimap surface and
//    in the 640x344 view surface (is anything drawn at all).
// Revert: delete this function and its call in d2vita_input_tick.
static void probe_surf(Cpu* c, int w, int h, uint32_t* nz, uint32_t* tot, int* first) {
    *nz = 0; *tot = 0; if (first) *first = -1;
    for (Surface& q : g_surf) {
        if (!q.alive || q.w != w || q.h != h) continue;
        const uint32_t len = (uint32_t)q.pitch * (uint32_t)q.h;
        const uint8_t* p = (const uint8_t*)c->hostptr(q.px, len);
        if (!p) return;
        uint32_t n = 0, t = 0; int fi = -1;
        for (uint32_t i = 0; i < len; i += 97u) { ++t; if (p[i]) { ++n; if (fi < 0) fi = (int)p[i]; } }
        *nz = n; *tot = t; if (first) *first = fi;
        return;
    }
}

// Third version (20:05): surfaces only, host steady_clock.
// Fourth version (20:35), after the 20:15 log. Facts of that log:
// - the map surface 042014c0 was FULL of terrain at 114 s (idx 64:7995
//   63:4899 65:2775) and all ZERO from 129 s to 219 s;
// - in between, the trace shows the game shifting its whole picture in iso
//   steps (+d,+d) then (-2k,+k): the view scrolls by itself into the black
//   out-of-map corner;
// - the pointer reached 566,479 at 115 s (bottom border of the scroll band).
// This version follows the VIEW: the global object 0x56d5f8 holds the current
// view at +0xc (FUN_00421410 is `MOV EAX,[ECX+0xc]`; every caller does
// `MOV ECX,0x56d5f8`), FUN_004656c0 stores the view position at view+0x114 /
// +0x118, and it clamps it to [0,mapW-1]x[0,mapH-1] read through
// [view+0x3c] -> +0x28 -> +8 / +0xc. It also reads the cursor the guest sees
// (wx86_get_cursor = what GetCursorPos returns).
// One line per view change (40 max, 1 byte in 381), plus every 15 s one line
// per key surface (primary, 640x344 map, 280x140 minimap) with the histogram
// of v3 (nz share, 3 most common indices, middle band).
static void probe_top3(const uint32_t* hist, int* i1, uint32_t* c1,
                        int* i2, uint32_t* c2, int* i3, uint32_t* c3) {
    *i1 = *i2 = *i3 = -1; *c1 = *c2 = *c3 = 0;
    for (int i = 0; i < 256; ++i) {
        const uint32_t v = hist[i];
        if (v > *c1) { *i3 = *i2; *c3 = *c2; *i2 = *i1; *c2 = *c1; *i1 = i; *c1 = v; }
        else if (v > *c2) { *i3 = *i2; *c3 = *c2; *i2 = i; *c2 = v; }
        else if (v > *c3) { *i3 = i; *c3 = v; }
    }
}
static void probe_band(Cpu* c, const Surface& q, int y0, int y1,
                       uint32_t* nz, uint32_t* tot,
                       int* i1, uint32_t* c1, int* i2, uint32_t* c2, int* i3, uint32_t* c3) {
    uint32_t hist[256]; std::memset(hist, 0, sizeof hist);
    *nz = 0; *tot = 0;
    const uint8_t* p = (const uint8_t*)c->hostptr(q.px, (uint32_t)q.pitch * (uint32_t)q.h);
    if (p) {
        for (int y = y0; y < y1; ++y) {
            const uint8_t* row = p + (size_t)y * q.pitch;
            for (int x = 0; x < q.w; x += 7) { const uint8_t v = row[x]; ++hist[v]; ++*tot; if (v) ++*nz; }
        }
    }
    probe_top3(hist, i1, c1, i2, c2, i3, c3);
}

// Fifth version (2026-12-16), after the 07:28 log: the +0xc global of
// 0x56d5f8 never held a view pointer in game (v4 printed no line at all), and
// KEY SURFACE WATCH (2026-12-16 11:20). The 10:39 log says the 640x344 map
// surface is all zero at 82 s and has terrain at 97 s, after the stick border
// keys at 85-91 s and the click at 95 s. The 15 s probe cannot say WHEN the
// picture appears. This samples the map, the minimap and the primary every
// 2 s from 50 s and logs when the zero/non-zero state of the map or minimap
// changes, or every 30 s (32 lines max): `face t=.. carte=nz/tot mini=nz/tot
// prim=nz/tot`. Revert: delete this function and its call.
static void probe_keyface(Cpu* c, uint32_t tms) {
    static uint32_t last = 0, lastPer = 0; static int lastState = -1, lines = 0;
    if (tms < 50000u) return;
    if (last && (uint32_t)(tms - last) < 2000u) return;
    last = tms;
    uint32_t mnz = 0, mtot = 0, snz = 0, stot = 0, pnz = 0, ptot = 0, znz = 0, ztot = 0;
    for (Surface& q : g_surf) {
        if (!q.alive || q.bpp != 8) continue;
        const int prim = (g_primary && surf_of(*c, g_primary) == &q) ? 1 : 0;
        const bool isMap = (q.w == 640 && q.h == 344), isMini = (q.w == 280 && q.h == 140);
        if (!isMap && !isMini && !prim) continue;
        const uint32_t len = (uint32_t)q.pitch * (uint32_t)q.h;
        const uint8_t* p = (const uint8_t*)c->hostptr(q.px, len);
        if (!p) continue;
        uint32_t nz = 0, tot = 0;
        for (uint32_t i = 0; i < len; i += 97u) { ++tot; if (p[i]) ++nz; }
        if (isMap) { mnz = nz; mtot = tot; }
        else if (isMini) { snz = nz; stot = tot; }
        else {
            pnz = nz; ptot = tot;
            // 13:42 log: the map surface (640x344) has terrain but the
            // screen can still be black: view::draw skips its map blit while
            // the view did not move. Count non-zero pixels of the PRIMARY in
            // the map zone (y 20..353) so the next log says whether the
            // player actually sees the map or a black area.
            for (int y = 20; y < q.h && y < 354; y += 6)
                for (int x = 1; x < q.w; x += 7) {
                    ++ztot;
                    if (p[(size_t)y * (size_t)q.pitch + (size_t)x]) ++znz;
                }
        }
    }
    const int state = (mnz ? 1 : 0) | (snz ? 2 : 0) | (znz ? 4 : 0);
    const bool due = (lastState < 0) || (state != lastState) || (uint32_t)(tms - lastPer) >= 30000u;
    if (!due || lines >= 32) return;
    ++lines; lastState = state; lastPer = tms;
    jp("[ddraw] face t=%u ms: carte=%u/%u mini=%u/%u prim=%u/%u zone=%u/%u",
       (unsigned)tms, mnz, mtot, snz, stot, pnz, ptot, znz, ztot);
}

extern "C" void ddraw_aoe_probe(Cpu* c, uint32_t hwnd) {
    (void)hwnd;
    if (!c) return;
    static uint32_t t0 = 0, last = 0; static int n = 0;
    const uint32_t now = (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now().time_since_epoch()).count();
    if (!t0) t0 = now;
    // ---- the screen object (cursor gates): every tick, on change -----------
    probe_screen_cursor(c, (unsigned)(now - t0));
    // ---- when does the map/minimap surface get a picture (every 2 s) -------
    probe_keyface(c, (unsigned)(now - t0));
    // ---- key surfaces every 15 s ------------------------------------------
    if (n >= 14) return;
    if ((uint32_t)(now - t0) < 60000u) return;
    if (last && (uint32_t)(now - last) < 15000u) return;
    last = now; ++n;
    jp("[ddraw] sonde t=%u ms: surfaces cles", (unsigned)(now - t0));
    for (Surface& q : g_surf) {
        if (!q.alive || q.bpp != 8 || q.pitch <= 0) continue;
        const int prim = (g_primary && surf_of(*c, g_primary) == &q) ? 1 : 0;
        if (!prim && !(q.w == 640 && q.h == 344) && !(q.w == 280 && q.h == 140)) continue;
        uint32_t nz = 0, tot = 0, c1 = 0, c2 = 0, c3 = 0, b1 = 0, b2 = 0, b3 = 0;
        int i1 = -1, i2 = -1, i3 = -1, k1 = -1, k2 = -1, k3 = -1;
        probe_band(c, q, 0, q.h, &nz, &tot, &i1, &c1, &i2, &c2, &i3, &c3);
        uint32_t bnz = 0, btot = 0;
        probe_band(c, q, q.h / 4, (3 * q.h) / 4, &bnz, &btot, &k1, &b1, &k2, &b2, &k3, &b3);
        jp("[ddraw] sonde surf=%08x %dx%d caps=%08x locks=%d prim=%d nz=%u/%u idx=%02x:%u %02x:%u %02x:%u | bande nz=%u/%u idx=%02x:%u %02x:%u %02x:%u",
           q.obj, q.w, q.h, q.caps, q.locks, prim, nz, tot, i1 & 0xff, c1, i2 & 0xff, c2, i3 & 0xff, c3,
           bnz, btot, k1 & 0xff, b1, k2 & 0xff, b2, k3 & 0xff, b3);
    }
}

extern "C" int ddraw_present_boundary(Cpu* c) {
    if (!boundary_on() || !c || !g_primary) return 0;
    Surface* s = surf_of(*c, g_primary);
    if (!s || !g_wrDirty) return 0;          // nothing written since the last present
    if (!prim_flush(*c, *s)) return 0;       // refused by the 16 ms limiter
    ++g_preBnd;
    return 1;
}

// TEMP diag (delete with the two call sites): says whether the write path is
// taken at all, at most one line per second and 20 lines total.
void note_primary_present(Cpu& c, Surface& s, const char* why) {
    const uint32_t now = g_ops.tick_ms ? g_ops.tick_ms(c) : 0;
    static uint32_t lastLog = 0; static int lines = 0;
    if (lines < 20 && (!now || !lastLog || (uint32_t)(now - lastLog) >= 1000u)) {
        if (now) lastLog = now;
        ++lines;
        jp("[ddraw] %s -> primaire (%dx%dx%d, verrous=%d) caller=%08x : present",
           why, s.w, s.h, s.bpp, s.locks, guest_caller(c));
    }
    present_primary(c, s);
}

// Rect in guest memory -> clipped box. Returns false when nothing is visible.
bool rect_clip(Cpu& c, uint32_t rectva, int surfw, int surfh,
               int& l, int& t, int& r, int& b) {
    if (!rectva) { l = 0; t = 0; r = surfw; b = surfh; return surfw > 0 && surfh > 0; }
    l = (int)c.read_u32(rectva);
    t = (int)c.read_u32(rectva + 4);
    r = (int)c.read_u32(rectva + 8);
    b = (int)c.read_u32(rectva + 12);
    l = std::max(l, 0); t = std::max(t, 0);
    r = std::min(r, surfw); b = std::min(b, surfh);
    return l < r && t < b;
}

void fill_rect(Cpu& c, Surface& d, uint32_t rectva, uint32_t color) {
    int l, t, r, b;
    if (!rect_clip(c, rectva, d.w, d.h, l, t, r, b)) return;
    const int bpl = d.bpp / 8;
    uint32_t v = color;
    if (d.bpp == 8) v = color & 0xFFu;
    else if (d.bpp == 16) v = color & 0xFFFFu;
    uint8_t* dh = (uint8_t*)c.hostptr(d.px, (uint32_t)d.pitch * d.h);
    if (dh) {
        for (int y = t; y < b; ++y) {
            uint8_t* row = dh + (size_t)y * d.pitch + (size_t)l * bpl;
            if (bpl == 1) std::memset(row, (int)(v & 0xFFu), (size_t)(r - l));
            else for (int x = l; x < r; ++x) std::memcpy(row + (size_t)(x - l) * bpl, &v, bpl);
        }
        return;
    }
    for (int y = t; y < b; ++y)
        for (int x = l; x < r; ++x) c.write(d.px + (uint32_t)(y * d.pitch + x * bpl), &v, (uint32_t)bpl);
}

// Self-shifts of the PRIMARY (a copy of the primary onto itself with a vertical
// offset): this is how EMPIRES scrolls the map. Counted per 10 s and printed
// with "glisse=", so a log says whether the scroll uses this path at all.
static unsigned long long g_selfDn = 0, g_selfUp = 0;
// SIZE OF A COPY ONTO THE PRIMARY, per 10 s: full screen, large, small.
// The 14:06 run kills two theories at once: `glisse=0/0`, so the map is NOT
// scrolled by a self-copy, and `vblank=0`, so the display never scans the buffer
// being written. It also shows what is left: 73 copies onto the primary per
// second against 46 presented frames, i.e. 1.9 copies per shown frame. A map
// frame cannot be made of two copies, so the port still shows half-built frames
// -- which means the guest's pump is NOT a frame boundary.
//
// The fix needs a real end-of-frame signal. The natural one is a FULL-SCREEN
// copy onto the primary: the guest finishes its frame by handing its work
// surface over in one copy. These counters say whether such a copy exists.
// `plein=` close to the present count = it does; use it as the boundary.
static unsigned long long g_primFull = 0, g_primBig = 0, g_primSmall = 0;
// D2_PRESENTFULL (default 1, "=0" restores the pump-only gate): show the frame
// when the guest hands the WHOLE surface to the primary.
//
// The 14:25 run answers the question: of 848 copies onto the primary per 10 s,
// 815 cover 90 % or more of it (`plein=815 gros=0 petit=5`) and the port shows
// 441 frames (`present=441`). So every copy onto the primary IS a whole frame,
// and the port shows one only after every second one -- which is why
// `partiels=139..403` and `complets=0`: what reaches the display is a picture
// that changed in part only. That is the flicker, and the same defect is the
// smear. The copy itself is the frame boundary; present on it.
static unsigned long long g_preFullD = 0;
extern "C" int d2vita_draw_full_on(void) {
    static const int v = []{ const char* e = std::getenv("D2_PRESENTFULL");
                             return !(e && e[0] == '0' && e[1] == 0); }();
    return v;
}

// WHY A COPY WAS REFUSED (2026-12-14 burst, shot_1..8).
//
// The burst answers the three-way question: frames 1-4 differ by ~2 000 pixels
// only (the port's own arrow moving), and 5-6 differ by the same, so each
// picture was FINISHED when it reached the display -- not a half-drawn frame and
// not two alternating buffers. The finished picture is wrong: the 800-wide top
// bar and the panel sit at the right place, the map is black with a few strips
// of terrain, and frame 5 shows the panel's stone texture smeared up into the
// map in a stair. The scaler is therefore not sheared (it would shear the bar
// too), and the fault is under it: in the guest's own surface.
//
// A pixel that no copy ever wrote stays zero, and index 0 is black in AOE's
// table -- that is how a missing copy looks. Nothing counted a REFUSED copy
// before: these five counters say whether copies are dropped, and on which test.
static unsigned long long g_dropRect = 0, g_dropDest = 0, g_dropSurf = 0;
static unsigned long long g_dropBpp = 0, g_dropFlag = 0;
// Self-copies (one surface onto itself: how EMPIRES scrolls the map) on ANY
// surface. `glisse=` counted the primary only, so a scroll done on the 800x600
// work surface read as "no self-copy at all" -- which is what the 15:13 log says.
static unsigned long long g_selfAny = 0;
// D2_BLITTRACE=<n>: a copy trace armed by the L+Start screenshot request, so one
// press gives the pictures AND the copies that made them (see d2vita_shot_request
// in src/platform/vita_present.cpp). 64 lines is a few seconds of scrolling.
static volatile int g_trBudget = 0;
// Lock calls traced by the same press. The 17:18 run shows `IDS_Lock` live
// (1.8 % of native time, guest EIP 3a08049), and a ground drawn by hand through
// a locked pointer would leave NO trace at all in the copy trace. Eight lines
// are enough to see the surface, the returned pitch and the caller.
static volatile int g_lockBudget = 0;
// The same press also logs the SMALL copies, the ones the ground trace skips.
// A villager click rewrites a 21x24 box of the primary twice (restore at the old
// spot, sprite at the new one, see the 2026-12-14 19:37 log), and the player
// reports a smear there while the camera does not move. 200 lines: a click
// makes a handful, so this covers many clicks.
static volatile int g_trMiniBudget = 0;
extern "C" void ddraw_trace_arm(int n) {
    if (n > 0) { g_trBudget = n; g_lockBudget = 8; g_trMiniBudget = 200; }
}
// Copies skipped by the trace because they touch a surface 64 px or less on both
// sides: the pointer save/restore works through the 64x48 sprite. Reported as
// `mini=` so an empty trace is readable as "only pointer copies ran".
static unsigned long long g_trMini = 0;

// WHICH SURFACE ALREADY HOLDS THE BANDS (2026-12-14, src_1.bmp).
//
// The guest's own picture (src_1.bmp, 800x600x8, taken before the port scales
// it) holds bands of terrain 12 rows tall, 20 black rows apart, repeating every
// 32 rows, from y 264 to y 467. A pixel that no copy wrote stays zero, and index
// 0 is black, so those 20 rows were never painted or were painted black. No copy
// is refused (`refus: ... 0 0 0 0 0`).
//
// Three surfaces can hold that picture: the 800x600 primary, the 800x600 work
// surface and the game's OWN 800x464 map surface (caps 0x840). This dump names
// the one that already has the bands, i.e. which copy puts them there.
// Armed by the L+Start request (d2vita_shot_request), D2_SURFDUMP=<n> = how many
// times (default 1). Files: ux0:data/AOE2/surf_<k>_<w>x<h>.bmp, at most 6.
static volatile int g_surfDumpN = 0;
extern "C" void ddraw_surf_dump_arm(int n) { if (n > 0) g_surfDumpN = n; }

// 24-bit BMP, rows bottom-up, 8bpp expanded through the given palette.
static void bmp24_write(Cpu& c, const Surface& s, const uint8_t* pal, const char* path) {
    if (s.w <= 0 || s.w > 4096 || s.h <= 0) return;
    const uint8_t* base = (const uint8_t*)c.hostptr(s.px, (uint32_t)s.pitch * (uint32_t)s.h);
    if (!base) { jp("[ddraw] surf %s impossible: pixels illisibles (0x%08x)", path, s.px); return; }
    FILE* f = std::fopen(path, "wb");
    if (!f) { jp("[ddraw] surf %s IMPOSSIBLE (fopen)", path); return; }
    const uint32_t w = (uint32_t)s.w, h = (uint32_t)s.h, row = w * 3u, img = row * h;
    uint8_t hdr[54]; std::memset(hdr, 0, sizeof hdr);
    hdr[0] = 'B'; hdr[1] = 'M';
    auto put32 = [&](int off, uint32_t v) { hdr[off] = (uint8_t)v; hdr[off+1] = (uint8_t)(v >> 8);
                                            hdr[off+2] = (uint8_t)(v >> 16); hdr[off+3] = (uint8_t)(v >> 24); };
    put32(2, 54u + img); put32(10, 54u); put32(14, 40u); put32(18, w); put32(22, h);
    hdr[26] = 1; hdr[28] = 24; put32(34, img);
    std::fwrite(hdr, 1, sizeof hdr, f);
    static uint8_t line[4096 * 3];
    for (uint32_t y = h; y-- > 0; ) {
        const uint8_t* srow = base + (size_t)y * (size_t)s.pitch;
        if (s.bpp == 8) {
            if (!pal) std::memset(line, 0, row);
            else for (uint32_t x = 0; x < w; ++x) { const uint8_t* p = pal + (size_t)srow[x] * 4;
                line[x*3+0] = p[2]; line[x*3+1] = p[1]; line[x*3+2] = p[0]; }
        } else if (s.bpp == 32) {
            const uint32_t* q = (const uint32_t*)srow;
            for (uint32_t x = 0; x < w; ++x) { const uint32_t v = q[x];
                line[x*3+0] = (uint8_t)(v >> 16); line[x*3+1] = (uint8_t)(v >> 8); line[x*3+2] = (uint8_t)v; }
        } else {
            const uint16_t* q = (const uint16_t*)srow;
            for (uint32_t x = 0; x < w; ++x) { const uint32_t v = q[x];
                line[x*3+0] = (uint8_t)(((v >> 11) & 31u) * 255u / 31u);
                line[x*3+1] = (uint8_t)(((v >> 5) & 63u) * 255u / 63u);
                line[x*3+2] = (uint8_t)((v & 31u) * 255u / 31u); }
        }
        std::fwrite(line, 1, row, f);
    }
    std::fclose(f);
}
static void surf_dump_all(Cpu& c) {
    int k = 0;
    for (size_t i = 0; i < g_surf.size() && k < 6; ++i) {
        Surface& s = g_surf[i];
        if (!s.alive || (long long)s.w * (long long)s.h < 40000) continue;
        const uint32_t n = (uint32_t)s.pitch * (uint32_t)s.h;
        const uint8_t* base = (const uint8_t*)c.hostptr(s.px, n);
        uint32_t nz = 0;
        for (uint32_t o = 0; base && o < n; o += 97u) if (base[o]) ++nz;
        const uint8_t* pal = nullptr;
        if (s.bpp == 8) { Palette* p = pal_of(c, s.pal); if (!p) p = pal_of(c, g_devPal); if (p) pal = p->e; }
        char path[64];
        std::snprintf(path, sizeof path, "ux0:data/AOE2/surf_%d_%dx%d.bmp", ++k, s.w, s.h);
        bmp24_write(c, s, pal, path);
        jp("[ddraw] surf %s obj=0x%08x px=0x%08x %dx%dx%d pas=%d caps=0x%x prim=%d pal=%d echant_non_nuls=%u/%u",
           path, s.obj, s.px, s.w, s.h, s.bpp, s.pitch, s.caps,
           (g_primary && s.obj == g_primary) ? 1 : 0, pal ? 1 : 0,
           nz, (unsigned)((n + 96u) / 97u));
    }
}
static void surf_dump_if_armed(Cpu& c) {
    if (g_surfDumpN <= 0) return;
    --g_surfDumpN;
    surf_dump_all(c);
}

// EMPIRES paints its own cursor sprite (2026-12-16). The flag says so, and the
// presenter then stops drawing the port's gold arrow on top of it. Until now it
// was set only by a keyed blit straight onto the PRIMARY; the game actually
// paints the sprite with a keyed blit onto its WORK surface (0x04200938) and
// copies the work surface to the primary without a key, so the flag never rose
// and the port arrow covered the game's own cursor (the player: "no hand or
// spade icon, only the yellow arrow"). A small keyed blit whose destination
// starts at the guest cursor is the cursor; 3 hits are required, and each of
// the first 8 hits logs its geometry plus the caller.
static int g_guestPtr = 0;
static int g_guestPtrHits = 0;
// Time of the last keyed cursor blit. The game paints its own cursor only in
// the mission; on the main menu and the campaign map it paints none and wants
// the Windows arrow. g_guestPtr stayed 1 for good after mission 1, so the port
// arrow never came back and the campaign screen had no cursor (log of run 14:
// last "curseur du jeu" blit at 201 s, return to the campaign at 377 s).
// ddraw_guest_pointer() now drops the flag when no cursor blit came for 2 s.
static uint64_t g_guestCursorMs = 0;
static uint64_t guest_now_ms() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}
static void note_guest_cursor(Cpu& c, const Surface& d, const Surface& s, int dx, int dy, bool keyed) {
    if (!keyed) return;
    if (s.w > 64 || s.h > 64) return;
    uint32_t cx = 0, cy = 0; wx86_get_cursor(&cx, &cy);
    const int ddx = dx - (int)cx, ddy = dy - (int)cy;
    if (ddx < -16 || ddx > 16 || ddy < -16 || ddy > 16) return;
    g_guestCursorMs = guest_now_ms();
    if (g_guestPtr) return;
    ++g_guestPtrHits;
    static int n = 0;
    if (n < 8) { ++n;
        jp("[ddraw] curseur du jeu: blit cle=1 %dx%d dst=(%d,%d) surf=%dx%d curseur=%u,%u caller=%08x%s",
           s.w, s.h, dx, dy, d.w, d.h, cx, cy, guest_caller(c), n == 8 ? " (suite muette)" : ""); }
    if (g_guestPtrHits >= 3) g_guestPtr = 1;
}
// MINIMAP TRACE (2026-12-16): the minimap surface 0x04200948 (280x140) is all
// zero in every probe of the 07:28 log, and nothing in that log says what
// paints it. This logs (24 lines max, always on) every copy or Lock that
// touches a 280x140 surface, and every copy that lands in the diamond area of
// a screen-sized surface (x>=490, y>=370), with the caller. It says either who
// paints the minimap or that nothing ever does.
static void note_minimap(Cpu& c, const char* kind, const Surface& d, const Surface& s,
                         int dx, int dy, int w, int h) {
    // 2026-12-16 (2nd try): the 08:48 log spent all 24 lines on the panel top
    // strip (632x34 copied to (4,332)). Now: only the lower-right diamond area
    // (x>=460, y>=340, below the panel top strip) and one line per DISTINCT
    // copy signature, so repeated strips cannot use up the budget.
    static uint32_t seen[24]; static int n = 0;
    if (n >= 24) return;
    const bool onMini = (d.w == 280 && d.h == 140) || (s.w == 280 && s.h == 140);
    const bool full = (w >= d.w && h >= d.h);
    // 2026-12-15: the minimap now sits TOP RIGHT (screen x 420..620, y 13..106
    // at 640x480), so the old lower-right area never matched a copy. Keep both.
    const bool topRight = dx >= 380 && dy <= 140 && (dy + h) <= 175 && w >= 32 && w <= 400;
    const bool lowRight = dx >= 460 && dy >= 340 && (dy + h) <= 480 && w < 600;
    const bool inArea = !full && d.w >= 600 && d.h >= 400 && (topRight || lowRight);
    if (!onMini && !inArea) return;
    const uint32_t key = (guest_caller(c) ^ (uint32_t)(dx * 131 + dy * 17 + w * 7 + h * 5295)) * 2654435761u;
    for (int i = 0; i < n; ++i) if (seen[i] == key) return;
    seen[n++] = key;
    jp("[ddraw] mini: %s dst=%dx%d src=%dx%d dstxy=(%d,%d) %dx%d caller=%08x%s",
       kind, d.w, d.h, s.w, s.h, dx, dy, w, h, guest_caller(c), n == 24 ? " (suite muette)" : "");
}
// Source-to-destination copy with clipping; `keyed` skips source pixels equal
// to `key` (DDCKEY_SRCBLT). Both surfaces share the same format by contract
// (CreateSurface only ever makes the device's bpp).
void blit_rows(Cpu& c, Surface& d, const Surface& s, int dx, int dy, uint32_t srcrect,
               bool keyed, uint32_t key, int forceW = 0, int forceH = 0) {
    note_guest_cursor(c, d, s, dx, dy, keyed);
    note_minimap(c, "blit", d, s, dx, dy, s.w, s.h);
    int sx, sy, sw, sh;
    if (forceW > 0 && forceH > 0 && !srcrect) {
        // lpSrcRect NULL with a destination rect: the copy SIZE is the
        // destination rect's (see m_sf_blt). The origin stays the source's 0,0.
        sx = 0; sy = 0;
        sw = std::min(forceW, s.w); sh = std::min(forceH, s.h);
        if (sw <= 0 || sh <= 0) { ++g_dropRect; return; }
    } else {
        // rect_clip returns BOUNDS (l,t,r,b), not an origin and a size. Passing
        // its four outputs as (sx,sy,sw,sh) made the copy size the rect's
        // right and bottom edges: a 21x24 save with rect (325,246,346,270)
        // copied 346x270 pixels, clipped to the 64x48 sprite as 64x48. That is
        // the ground smear: every copy of a sub-rect read far more than asked
        // and wrote it at the destination. The 2026-12-14 20:01 trace shows it
        // directly (`petit ... src=(325,246,346,270) taille=64x48`).
        int l, t, r, b;
        if (!rect_clip(c, srcrect, s.w, s.h, l, t, r, b)) { ++g_dropRect; return; }
        sx = l; sy = t; sw = r - l; sh = b - t;
        if (sw <= 0 || sh <= 0) { ++g_dropRect; return; }
    }
    // The rect is already clipped to the source; clip to the destination too.
    if (dx < 0) { sx -= dx; sw += dx; dx = 0; }
    if (dy < 0) { sy -= dy; sh += dy; dy = 0; }
    sw = std::min(sw, d.w - dx);
    sh = std::min(sh, d.h - dy);
    if (sw <= 0 || sh <= 0) { ++g_dropDest; return; }
    const int bpl = d.bpp / 8;
    uint32_t kv = key;
    if (d.bpp == 8) kv = key & 0xFFu;
    else if (d.bpp == 16) kv = key & 0xFFFFu;
    uint8_t* dh = (uint8_t*)c.hostptr(d.px, (uint32_t)d.pitch * d.h);
    const uint8_t* sh8 = (const uint8_t*)c.hostptr(s.px, (uint32_t)s.pitch * s.h);
    const bool sameSurf = (s.px == d.px);
    if (sameSurf) ++g_selfAny;
    // D2_BLITTRACE=<n>: log the first n copies onto the primary, with the exact
    // geometry. The 2026-12-14 13:28 run shows the smear SURVIVES the frame
    // boundary (pompe= equals present=) and the row reversal, so the fault is in
    // a copy's arithmetic and not in when a frame is shown. This line names the
    // numbers that are wrong. 0 (default) = silent.
    {
        if (g_trBudget > 0) {
            const Surface* ps = g_primary ? surf_of(c, g_primary) : nullptr;
            const bool onPrim = (ps == &d);
            // The whole-surface handover runs ~80 times a second and is already
            // counted (`plein=`): it says nothing new. EVERY OTHER copy is
            // logged, whatever its size. The first trace kept only copies of
            // 30 000 pixels or more and the budget went to handovers, so the
            // many small copies that paint the map were never seen.
            const bool handover = onPrim && (long long)sw * (long long)sh * 10 >=
                                           (long long)d.w * (long long)d.h * 9;
            // The pointer is saved and drawn through a 64x48 sprite surface two or
            // three times per frame. In the 2026-12-14 17:18 log those copies used
            // ALL 64 budget lines, so the copies that paint the ground were never
            // seen. Skip any copy that touches a surface 64 px or less on BOTH
            // sides (`mini=`) and keep the budget for the ground tiles.
            const bool mini = (s.w <= 64 && s.h <= 64) || (d.w <= 64 && d.h <= 64);
            if (mini) {
                ++g_trMini;
                // Small copies with FULL geometry, on their own budget: this is
                // the pointer save/draw/restore path, and the only place a
                // click can leave a smear without moving the camera.
                if (g_trMiniBudget > 0) { --g_trMiniBudget;
                    int ql = 0, qt = 0, qr = 0, qb = 0;
                    if (srcrect) { ql = (int)c.read_u32(srcrect); qt = (int)c.read_u32(srcrect + 4);
                                   qr = (int)c.read_u32(srcrect + 8); qb = (int)c.read_u32(srcrect + 12); }
                    jp("[ddraw] petit dst=(%d,%d) src=(%d,%d,%d,%d) taille=%dx%d surf=%dx%d pas=%d/%d meme=%d cle=%d prim=%d caller=%08x%s",
                       dx, dy, ql, qt, qr, qb, sw, sh, s.w, s.h, (int)s.pitch, (int)d.pitch,
                       sameSurf ? 1 : 0, keyed ? 1 : 0, onPrim ? 1 : 0, guest_caller(c),
                       g_trMiniBudget == 0 ? " (suite muette)" : ""); } }
            else if (!handover) { --g_trBudget;
                int sl = 0, st = 0, sr = 0, sb = 0;
                if (srcrect) { sl = (int)c.read_u32(srcrect); st = (int)c.read_u32(srcrect + 4);
                               sr = (int)c.read_u32(srcrect + 8); sb = (int)c.read_u32(srcrect + 12); }
                jp("[ddraw] blit dst=(%d,%d) src=(%d,%d,%d,%d) taille=%dx%d surf=%dx%d pas=%d/%d meme=%d inv=%d cle=%d prim=%d caller=%08x",
                   dx, dy, sl, st, sr, sb, sw, sh, s.w, s.h, (int)s.pitch, (int)d.pitch,
                   sameSurf ? 1 : 0, (sameSurf && dy > sy) ? 1 : 0, keyed ? 1 : 0,
                   onPrim ? 1 : 0, guest_caller(c)); } } }
    // D2_MAPTRACE=<n>: the MINIMAP. The player reports it black while the map
    // itself is drawn (2026-12-15 09:47, shot_1.bmp next to the PC reference:
    // the diamond at the right end of the command panel holds no terrain).
    // Nothing in the log says what paints it: the generic trace skips both the
    // small copies and anything that is not the primary. This logs every copy
    // whose DESTINATION lands in the bottom band of the game's screen, whatever
    // its size and whichever surface it goes to, so the next run names the
    // drawer -- or shows that no copy ever lands there (the game's own diamond
    // surface stays empty). 40 lines at most, 0 (default) = silent.
    {
        static const int capM = []{ const char* e=std::getenv("D2_MAPTRACE");
                                    int v = e ? std::atoi(e) : 0;
                                    return v < 0 ? 0 : (v > 200 ? 200 : v); }();
        if (capM > 0 && d.w >= 600 && dy + sh > 470 && dy < 600 && dx < 800) {
            static int nM = 0;
            if (nM < capM) { ++nM;
                jp("[ddraw] carte copie dst=(%d,%d) taille=%dx%d dst=%dx%d src=%dx%d cle=%d prim=%d caller=%08x%s",
                   dx, dy, sw, sh, d.w, d.h, s.w, s.h, keyed ? 1 : 0,
                   (g_primary && surf_of(c, g_primary) == &d) ? 1 : 0, guest_caller(c),
                   nM == capM ? " (suite muette)" : ""); }
        }
    }
    bool toPrimFull = false;
    if (g_primary) { const Surface* ps = surf_of(c, g_primary);
        if (ps == &d) {
            if (sameSurf) { if (dy > sy) ++g_selfDn; else if (dy < sy) ++g_selfUp; }
            const long long a = (long long)sw * (long long)sh;
            const long long t = (long long)d.w * (long long)d.h;
            if (a * 10 >= t * 9) { ++g_primFull; toPrimFull = true; }
            else if (a * 4 >= t)  ++g_primBig;
            else                  ++g_primSmall; } }
    // Called once the pixels are in place: a full handover to the primary ends
    // the guest's frame, so the display gets a finished picture. The 16 ms
    // limiter inside prim_flush still protects the presenter.
    auto flush_full = [&]() {
        if (!toPrimFull || !d2vita_draw_full_on()) return;
        if (prim_flush(c, d)) ++g_preFullD;
    };
    // One memcpy per ROW instead of one per PIXEL. The per-pixel loop was 97.9 %
    // of the native time in the 2026-12-13 20:06 log (`natif 1: 10156543us
    // 97.9% DDRAWVT.dll!IDS_Blt`, ~26 ms for a 21x24 blit): that starvation is
    // what made a click take seconds. Both surfaces are mapped and share the
    // format by contract, so an unkeyed copy is a plain row move.
    // D2_BLITROWS=0 restores the per-pixel loop for an A/B.
    // VERTICAL OVERLAP IN A SELF-BLIT: ROWS MUST GO BOTTOM-UP.
    //
    // EMPIRES scrolls the map by blitting the PRIMARY onto itself (this is why
    // the primary keeps the previous frame: it is cleared once, then shifted).
    // Within one row a memmove handles the overlap, but ROWS were always copied
    // from the first to the last. For a scroll DOWN (dy > sy) row k is written to
    // row k+dy-sy, and by the time row k+dy-sy is READ as a source it has already
    // been overwritten. The copy then smears itself: repeated columns, black
    // bands, the terrain keeps old strips. The 2026-12-14 screenshots show exactly
    // that (a black map with vertical strips of terrain that repeat).
    //
    // Fix: when the destination is BELOW the source on the same surface, copy the
    // rows from the last to the first. Every other case keeps the old order, and
    // the overlap-free cases are untouched.
    static const bool rows_on = []{ const char* e = std::getenv("D2_BLITROWS");
                                    return !(e && e[0] == '0' && e[1] == 0); }();
    const bool rev = sameSurf && dy > sy;              // destination below source
    if (rows_on && dh && sh8 && !keyed) {
        const size_t nbytes = (size_t)sw * (size_t)bpl;
        // FULL-WIDTH, NO PADDING: the rows are one contiguous block, so ONE
        // memmove/memcpy does it. EMPIRES hands its whole 800x600 work surface
        // to the primary ~63 times a second (628 in 10 s in the 2026-12-22
        // log); 600 row calls of 800 bytes become one call of 480 KB, and for
        // a same-surface shift the block move is still overlap-correct.
        if (sx == 0 && dx == 0 && sw == s.w && sw == d.w &&
            s.pitch == (int)nbytes && d.pitch == (int)nbytes) {
            uint8_t* db = dh + (size_t)dy * d.pitch;
            const uint8_t* sb = sh8 + (size_t)sy * s.pitch;
            if (sameSurf) std::memmove(db, sb, (size_t)sh * (size_t)d.pitch);
            else          std::memcpy(db, sb, (size_t)sh * (size_t)d.pitch);
            ++g_blts;
            flush_full();
            return;
        }
        for (int i = 0; i < sh; ++i) {
            const int y = rev ? (sh - 1 - i) : i;
            const uint8_t* srow = sh8 + (size_t)(sy + y) * s.pitch + (size_t)sx * bpl;
            uint8_t*       drow = dh  + (size_t)(dy + y) * d.pitch + (size_t)dx * bpl;
            if (sameSurf) std::memmove(drow, srow, nbytes);  // overlap: order is defined
            else          std::memcpy(drow, srow, nbytes);
        }
        ++g_blts;
        flush_full();
        return;
    }
    // KEYED copy with the pixel size known: the generic loop below calls
    // std::memcpy TWICE PER PIXEL through a runtime length, and the palette
    // (8bpp) path is the common one in game (sprites, UI pieces, glyphs).
    // Same order and same skip rule -> identical pixels. D2_BLITKEY=0
    // restores the generic loop for an A/B.
    static const bool key_fast = []{ const char* e = std::getenv("D2_BLITKEY");
                                     return !(e && e[0] == '0' && e[1] == 0); }();
    if (key_fast && keyed && sh8 && dh && (bpl == 1 || bpl == 2 || bpl == 4)) {
        const bool back = sameSurf && dx > sx;   // rightward self-copy: walk backwards
        for (int i = 0; i < sh; ++i) {
            const int y = rev ? (sh - 1 - i) : i;
            const uint8_t* srow = sh8 + (size_t)(sy + y) * s.pitch;
            uint8_t*       drow = dh  + (size_t)(dy + y) * d.pitch;
            if (bpl == 1) {
                const uint8_t k = (uint8_t)kv;
                for (int kx = 0; kx < sw; ++kx) {
                    const int x = back ? (sw - 1 - kx) : kx;
                    const uint8_t v = srow[sx + x];
                    if (v != k) drow[dx + x] = v;
                }
            } else if (bpl == 2) {
                const uint16_t k = (uint16_t)kv;
                const uint16_t* s16 = (const uint16_t*)srow; uint16_t* d16 = (uint16_t*)drow;
                for (int kx = 0; kx < sw; ++kx) {
                    const int x = back ? (sw - 1 - kx) : kx;
                    const uint16_t v = s16[sx + x];
                    if (v != k) d16[dx + x] = v;
                }
            } else {
                const uint32_t k = kv;
                const uint32_t* s32 = (const uint32_t*)srow; uint32_t* d32 = (uint32_t*)drow;
                for (int kx = 0; kx < sw; ++kx) {
                    const int x = back ? (sw - 1 - kx) : kx;
                    const uint32_t v = s32[sx + x];
                    if (v != k) d32[dx + x] = v;
                }
            }
        }
        ++g_blts;
        flush_full();
        return;
    }
    for (int i = 0; i < sh; ++i) {
        const int y = rev ? (sh - 1 - i) : i;
        const uint8_t* srow;
        uint8_t* drow;
        if (sh8 && dh) { srow = sh8 + (size_t)(sy + y) * s.pitch; drow = dh + (size_t)(dy + y) * d.pitch; }
        else { srow = nullptr; drow = nullptr; }
        for (int k = 0; k < sw; ++k) {
            // Same surface, destination to the RIGHT: a forward copy would read
            // pixels this pass already overwrote. Walk backwards then.
            const int x = (sameSurf && dx > sx) ? (sw - 1 - k) : k;
            uint32_t v = 0;
            if (srow) std::memcpy(&v, srow + (size_t)(sx + x) * bpl, bpl);
            else if (!c.read(s.px + (uint32_t)((sy + y) * s.pitch + (sx + x) * bpl), &v, (uint32_t)bpl)) break;
            if (keyed && (v & (d.bpp == 8 ? 0xFFu : d.bpp == 16 ? 0xFFFFu : 0xFFFFFFFFu)) == kv) continue;
            if (drow) std::memcpy(drow + (size_t)(dx + x) * bpl, &v, bpl);
            else c.write(d.px + (uint32_t)((dy + y) * d.pitch + (dx + x) * bpl), &v, (uint32_t)bpl);
        }
    }
    ++g_blts;
    flush_full();
}

// ---- shared COM bodies -----------------------------------------------------
uint32_t m_qi(Cpu& c) {
    if (uint32_t pp = c.arg(2)) c.write_u32(pp, 0);
    // Bounded, but worth naming: a guest asking for IDirectDraw2/IDirectDraw4
    // and getting E_NOINTERFACE is a real answer, and its ABSENCE from a boot
    // log would hide that the guest never asked at all. Eight lines cover the
    // init-time probes; the count stops any repetition from flooding the log.
    static int qn = 0;
    if (qn++ < 8)
        jp("[ddraw] QueryInterface(this=0x%08x iid=0x%08x) -> E_NOINTERFACE", c.arg(0), c.arg(1));
    return kNoInterface;
}
uint32_t m_addref(Cpu& c) {
    const uint32_t s = c.arg(0);
    if (!s) return 0;
    const uint32_t r = c.read_u32(s + 12) + 1;
    c.write_u32(s + 12, r);
    return r;
}
uint32_t m_dd_release(Cpu& c) {
    const uint32_t s = c.arg(0);
    if (!s) return 0;
    uint32_t r = c.read_u32(s + 12);
    if (r) --r;
    c.write_u32(s + 12, r);
    if (!r) { if (g_devObj == s) g_devObj = 0; }
    return r;
}
uint32_t m_pal_release(Cpu& c) {
    const uint32_t s = c.arg(0);
    if (!s) return 0;
    uint32_t r = c.read_u32(s + 12);
    if (r) --r;
    c.write_u32(s + 12, r);
    if (!r) { if (Palette* p = pal_of(c, s)) p->alive = false; if (g_devPal == s) g_devPal = 0; }
    return r;
}
uint32_t m_surf_release(Cpu& c) {
    const uint32_t s = c.arg(0);
    if (!s) return 0;
    uint32_t r = c.read_u32(s + 12);
    if (r) --r;
    c.write_u32(s + 12, r);
    if (!r) {
        // The pixel memory stays allocated (the VA arena never frees), but the
        // object and its slice of the surface table are reused on the next
        // CreateSurface — a resolution change must not leak a slot per switch.
        if (Surface* p = surf_of(c, s)) { p->alive = false; p->obj = 0; p->next = 0; }
        if (g_primary == s) g_primary = 0;
        if (g_front == s) g_front = 0;
    }
    return r;
}

// ---- IDirectDraw -----------------------------------------------------------
uint32_t m_dd_compact(Cpu&) { return kOk; }
uint32_t m_dd_createclipper(Cpu& c) {
    const uint32_t dev = c.arg(0), flags = c.arg(1), pp = c.arg(2), outer = c.arg(3);
    if (!dev || !pp) return kInvalidParam;
    // Aggregation is refused rather than faked: E_NOINTERFACE is this file's
    // answer for every interface it does not provide.
    if (outer) { jp("[ddraw] CreateClipper: agregation refusee (outer=0x%08x)", outer); return kNoInterface; }
    if (!g_vtClipVa) { jp("[ddraw] CreateClipper: vtable clipper absente"); return kGeneric; }
    g_clip.push_back(Clip());
    const uint32_t idx = (uint32_t)g_clip.size() - 1;
    const uint32_t obj = alloc_obj(g_vtClipVa, MAGIC_CLIP, idx);
    if (!obj) { g_clip.pop_back(); return kGeneric; }
    g_clip[idx].obj   = obj;
    g_clip[idx].alive = true;
    c.write_u32(pp, obj);
    jp("[ddraw] CreateClipper(flags=0x%x) -> DD_OK (objet 0x%08x, hwnd=0)", flags, obj);
    return kOk;
}
uint32_t m_dd_createpalette(Cpu& c) {
    const uint32_t dev = c.arg(0), entries = c.arg(2), pp = c.arg(3);
    if (!dev || !pp) return kInvalidParam;
    const uint32_t obj = pal_new(c, entries);
    if (!obj) return kGeneric;
    // One display, one palette: the first one created is the device's default,
    // the same way a real adapter has a selected table before SetPalette.
    if (!g_devPal) g_devPal = obj;
    c.write_u32(pp, obj);
    jp("[ddraw] CreatePalette -> 0x%08x", obj);
    return kOk;
}
uint32_t m_dd_duplicate(Cpu&) { return notimpl(7, "IDirectDraw::DuplicateSurface"); }

// ---- display modes ---------------------------------------------------------
// Only modes the host presenter can actually show. Both fit d2vita_present's
// 960x544 staging slot (640x480 = 307200 B, 800x600 = 480000 B, against
// 522240 B available); 1024x768 8bpp is 786432 B and would be dropped with
// "IMAGE JETEE", so offering it would let the guest switch to a mode that
// then shows nothing.
struct Mode { int w, h; };
const Mode kModes[] = { {640, 480}, {800, 600} };
int const kModeCount = (int)(sizeof kModes / sizeof kModes[0]);

// D2_MODE640=1: offer ONLY 640x480 in EnumDisplayModes. The guest enumerates
// both modes and picks 800x600 itself (17:33 log lines 160-180), so the LIST
// is filtered and the guest still decides -- its panel is laid out for the
// mode it picks. Refusing 800x600 at SetDisplayMode would leave the guest
// drawing an 800x600 layout into a 640x480 surface. The present path then
// scales 640x480 to 960x544 (aspect kept: 725x544, 1.13x instead of 0.907x;
// with D2_ASPECT=etire it fills the panel at 1.5x wide). Default 0: both
// modes, the shipping behaviour.
bool mode640_only() {
    static const int v = []{ const char* e = std::getenv("D2_MODE640");
                             return e && std::atoi(e) != 0; }();
    return v != 0;
}

uint32_t g_modeDesc = 0;   // guest scratch descriptor handed to each callback

// Guest callbacks, run synchronously the way Windows does it. Three details
// are what keep it from corrupting the guest:
//   * the frame (arguments + a sentinel return address) is built BELOW the
//     guest's live ESP, exactly where a real `call` puts it. Bridge::call_va
//     builds its frame at the TOP of the stack — right for a host-initiated
//     call, wrong here: it would sit above frames the guest is still using.
//   * ESP and EBP are saved and restored. The trap tail adds its `ret N`
//     adjustment to whatever ESP the shim returns with (cpu.h
//     trap_epilogue), so leaving it moved corrupts the caller's stack; and
//     the frame zeroes EBP, which a callback would then restore into its
//     caller's frame pointer.
//   * the callback is entered with a fresh EBP, as any Windows callback is.
bool guest_call(Cpu& c, uint32_t va, const std::vector<uint32_t>& args, uint32_t& ret) {
    if (!g_br) return false;
    const uint32_t save_esp = c.reg(R_ESP), save_ebp = c.reg(R_EBP);
    uint32_t esp = save_esp;
    for (size_t i = args.size(); i-- > 0;) { esp -= 4u; c.write_u32(esp, args[i]); }
    esp -= 4u; c.write_u32(esp, g_br->sentinel());
    c.set_reg(R_ESP, esp);
    c.set_reg(R_EBP, 0);
    // DIAGNOSTIC (0.2.3+c7367f2e0d50): the guest stopped right after
    // DirectDrawCreate, at the first callback this file ever invokes. These two
    // lines bracket the nested activation: "entree" is written BEFORE c.run(),
    // "rendu" only after it returns. A boot log that ends on "entree" puts the
    // stop INSIDE the nested run, not in the guest caller — which is what
    // separates "EnumDisplayModes never got here" from "the callback never
    // came back".
    //
    // Why that is the expected shape: this shim body runs inside a trap, so the
    // GIL is already held when c.run() starts. The callback returns to
    // g_br->sentinel(), a trap-window VA, and CpuBox86::run() dispatches it
    // through its trap guard (cpu_box86.cpp, TrapGuard) — while gil.h states
    // the lock is NON-recursive ("never nest lock()"). The trap taken by the
    // callback's return therefore re-enters a mutex this thread already owns.
    jp("[ddraw] rappel: entree 0x%08x (%u arg, esp=0x%08x ebp=0x%08x, cadre=0x%08x)",
       va, (unsigned)args.size(), save_esp, save_ebp, esp);
    const char* fault = nullptr;
    bool ok;
    {
        // THE GIL MUST BE RELEASED AROUND THE NESTED RUN. This shim body is
        // entered from the trap dispatch, i.e. under CpuBox86::run's TrapGuard
        // (cpu_box86.cpp -> gil::lock). The callback returns to
        // g_br->sentinel(), a TRAP-WINDOW VA, so dispatching that return takes
        // the same guard again — and gil.h declares the lock NON-recursive
        // ("never nest lock()"), while gil::lock() is a bare
        // pthread_mutex_lock. Holding it across c.run() therefore deadlocks
        // this thread on the callback's first trap: no fault, no crash report,
        // just a frozen picture. That is exactly the 0.2.3+c7367f2e0d50 hang
        // (PROLOG eip=0x0393ca30 with nothing after it).
        //
        // Same rule the scheduler already follows for its own run:
        // sched_native.cpp run_guest() — "translated code must run WITHOUT the
        // GIL: release around cpu_->run() — the trap dispatch re-takes it per
        // shim". gil::Release is inert under the cooperative backend.
        //
        // WHAT THE RELEASED WINDOW PERMITS: another guest thread can enter this
        // file's shims and mutate g_surf / g_pal / g_modeDesc while the
        // callback runs. So nothing here — and nothing in a caller — may keep a
        // Surface* or Palette* across this call; after it, every object is
        // re-derived through surf_of()/pal_of(). m_dd_enummodes only keeps
        // guest VAs plus the const kModes entry, which is why it is safe.
        gil::Release rel;
        ok = c.run(va, &fault);
    }
    const uint32_t eax = c.reg(R_EAX);
    c.set_reg(R_ESP, save_esp);
    c.set_reg(R_EBP, save_ebp);
    jp("[ddraw] rappel: rendu 0x%08x ok=%d eax=0x%08x", va, ok ? 1 : 0, eax);
    if (!ok) {
        jp("[ddraw] rappel invite 0x%08x : defaut (%s)", va, fault ? fault : "?");
        return false;
    }
    ret = eax;
    return true;
}

uint32_t m_dd_enummodes(Cpu& c) {
    const uint32_t flags = c.arg(1), filter = c.arg(2), ctx = c.arg(3), cb = c.arg(4);
    // Entry marker: "the guest reached this slot, with these arguments". Its
    // absence means the guest never called it; its presence with no mode line
    // means the callback is where execution stopped.
    jp("[ddraw] EnumDisplayModes: entree this=0x%08x flags=0x%x filtre=0x%08x ctx=0x%08x cb=0x%08x esp=0x%08x",
       c.arg(0), flags, filter, ctx, cb, c.reg(R_ESP));
    // A filter is a DDSURFACEDESC the guest filled in; only the fields whose
    // DDSD_ bit is set constrain the list, the way DirectDraw reads it.
    int fw = 0, fh = 0, fbpp = 0;
    uint32_t flavour = 108;                   // DX3 struct unless the guest says 2
    if (filter) {
        Desc d;
        if (desc_parse(c, filter, d)) {
            flavour = d.size;
            if (d.flags & DDSD_WIDTH)  fw = d.w;
            if (d.flags & DDSD_HEIGHT) fh = d.h;
            if (d.flags & DDSD_PIXELFORMAT) fbpp = (int)c.read_u32(filter + 0x48u + 0x0Cu);
        } else {
            jp("[ddraw] EnumDisplayModes: filtre 0x%08x ignore (dwSize=%u, 108/124 attendu)",
               filter, c.read_u32(filter));
        }
    }

    int n = 0;
    for (int i = 0; i < kModeCount; ++i) {
        const Mode& md = kModes[i];
        if (mode640_only() && (md.w != 640 || md.h != 480)) continue;
        if (fw && md.w != fw) continue;
        if (fh && md.h != fh) continue;
        if (fbpp && fbpp != 8) continue;
        ++n;
        if (!cb) { jp("[ddraw] EnumDisplayModes: mode %dx%dx8 (%s)", md.w, md.h, "pas de callback"); continue; }
        if (!g_modeDesc) {
            if (!g_ops.va_alloc) { jp("[ddraw] EnumDisplayModes: va_alloc absent, liste abandonnee"); return kGeneric; }
            g_modeDesc = g_ops.va_alloc(124);
            if (!g_modeDesc) { jp("[ddraw] EnumDisplayModes: pas de memoire pour le descripteur"); return kGeneric; }
            for (int k = 0; k < 31; ++k) c.write_u32(g_modeDesc + 4u * (uint32_t)k, 0);
        }
        Surface m;
        m.w = md.w; m.h = md.h; m.bpp = 8; m.pitch = md.w;
        c.write_u32(g_modeDesc, flavour);     // desc_fill keeps the caller's dwSize
        desc_fill(c, g_modeDesc, m);
        // A mode is not a surface: it has no memory, no caps, no back buffer.
        c.write_u32(g_modeDesc + 0x04, DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH | DDSD_PIXELFORMAT);
        c.write_u32(g_modeDesc + 0x14, 0);
        c.write_u32(g_modeDesc + 0x24, 0);
        c.write_u32(g_modeDesc + 0x68, 0);
        uint32_t r = 0;
        jp("[ddraw] EnumDisplayModes: rappel mode #%d %dx%dx8 (cb=0x%08x desc=0x%08x)",
           n, md.w, md.h, cb, g_modeDesc);
        if (!guest_call(c, cb, { g_modeDesc, ctx }, r)) return kGeneric;
        jp("[ddraw] EnumDisplayModes: mode #%d %dx%dx8 -> callback=0x%08x%s",
           n, md.w, md.h, r, r ? "" : " (DDENUMRET_CANCEL, arret)");
        if (r == 0) break;                    // DDENUMRET_CANCEL
    }
    jp("[ddraw] EnumDisplayModes(flags=0x%x, filtre=%dx%dx%d, cb=0x%08x) -> DD_OK, %d mode(s)%s",
       flags, fw, fh, fbpp, cb, n, n ? "" : " (liste vide)");
    return kOk;
}
uint32_t m_dd_enumsurfaces(Cpu&) { return notimpl(9, "IDirectDraw::EnumSurfaces"); }
uint32_t m_dd_flipgdi(Cpu&) { return kOk; }
uint32_t m_dd_getcaps(Cpu& c) {
    // EMPIRES2.EXE (0x43cd55) pushes THREE words before the indirect call through
    // vtable +0x2c and does no cleanup of its own, so the callee owns the whole
    // 16-byte frame: `push $0` (lpDDHELCaps = NULL), `push &caps` where the
    // pointed-to DDCAPS was pre-sized to 0x13c = 316 bytes (DDCAPS_DX3) at
    // 0x43cd3f, then `push this`. This slot is therefore registered with TWO
    // explicit parameters matching those pushes, and the NULL one is unused.
    //
    // With one parameter the trap popped only 12 bytes (ret + this +
    // lpDDDriverCaps) and left the guest's `push $0` on top of ESP. The routine
    // that makes this call ends in a constant epilogue (`add $0x60c,%esp`) that
    // preserves whatever skew it was handed, so the surplus word travelled out
    // to its `ret $0x20` and was popped as part of the return address. The
    // [retnprobe] trace at that epilogue confirmed the skew: [esp]=0x00000000
    // with the real return address 0x0397604d sitting at [esp+4].
    //
    // arg(2) is lpDDHELCaps and stays unread: this port has no separate
    // hardware/emulation split to report, and the only caller passes NULL.
    const uint32_t drv = c.arg(1);
    jp("[ddraw] GetCaps(this=0x%08x drv=0x%08x) -> DD_OK (BLT|CANBLTSYSMEM)",
       c.arg(0), drv);
    if (drv) {
        uint32_t size = c.read_u32(drv);
        if (size < 16u || size > 4096u) size = 380u;      // nonsense dwSize: assume DDCAPS_DX5
        for (uint32_t o = 0; o < size; o += 4u) c.write_u32(drv + o, 0);
        c.write_u32(drv + 0x00, size);
        // BLT + CANBLTSYSMEM only: claiming stretch/colour-fill/effects caps
        // would invite the guest to use paths this shim does not implement.
        c.write_u32(drv + 0x04, 0x00000040u | 0x80000000u);
    }
    return kOk;
}
uint32_t m_dd_getdisplaymode(Cpu& c) {
    const uint32_t d = c.arg(1);
    if (!d) return kInvalidParam;
    uint32_t size = c.read_u32(d);
    if (size != 108u && size != 124u) return kInvalidParam;
    for (uint32_t o = 0; o < size; o += 4u) c.write_u32(d + o, 0);
    c.write_u32(d + 0x00, size);
    c.write_u32(d + 0x04, DDSD_HEIGHT | DDSD_WIDTH | DDSD_PIXELFORMAT);
    c.write_u32(d + 0x08, (uint32_t)g_devH);
    c.write_u32(d + 0x0C, (uint32_t)g_devW);
    pixfmt_write(c, d + 0x48, g_devBpp);
    return kOk;
}
uint32_t m_dd_getfourcc(Cpu& c) {
    if (uint32_t n = c.arg(1)) c.write_u32(n, 0);
    return kOk;
}
uint32_t m_dd_getgdisurface(Cpu& c) {
    if (uint32_t pp = c.arg(1)) c.write_u32(pp, g_primary);
    return g_primary ? kOk : kGeneric;
}
uint32_t m_dd_getmonitorfreq(Cpu& c) {
    if (uint32_t p = c.arg(1)) c.write_u32(p, 60u);
    return kOk;
}
uint32_t m_dd_getscanline(Cpu& c) {
    if (uint32_t p = c.arg(1)) c.write_u32(p, 0u);
    return kOk;
}
uint32_t m_dd_getvblank(Cpu& c) {
    if (uint32_t p = c.arg(1)) c.write_u32(p, 1u);    // in vertical blank: "ready"
    return kOk;
}
uint32_t m_dd_initialize(Cpu&) { return kOk; }
uint32_t m_dd_restoremode(Cpu&) { return kOk; }
uint32_t m_dd_setcoop(Cpu& c) {
    g_coop = c.arg(2);
    jp("[ddraw] SetCooperativeLevel(hwnd=0x%08x, flags=0x%x)", c.arg(1), g_coop);
    return kOk;
}
uint32_t m_dd_setdisplaymode(Cpu& c) {
    const int w = (int)c.arg(1), h = (int)c.arg(2), bpp = (int)c.arg(3);
    if (w <= 0 || h <= 0) return kInvalidParam;
    if (bpp != 8 && bpp != 32) {
        jp("[ddraw] SetDisplayMode(%dx%dx%d) REFUSE: seul 8 et 32 bpp sont implementes", w, h, bpp);
        return kGeneric;
    }
    if ((long long)w * h > 1024 * 768) {
        jp("[ddraw] SetDisplayMode(%dx%d) REFUSE: plus grand que 1024x768", w, h);
        return kGeneric;
    }
    g_devW = w; g_devH = h; g_devBpp = bpp;
    jp("[ddraw] SetDisplayMode -> %dx%dx%d", w, h, bpp);
    return kOk;
}
uint32_t m_dd_waitvblank(Cpu&) { return kOk; }         // never blocks: the presenter already paces
uint32_t m_dd_getvidmem(Cpu& c) {
    // 4 MiB reported as free. A guest that budgets surface memory from this
    // number must see something plausible; the VA arena really does have room.
    if (uint32_t total = c.arg(2)) c.write_u32(total, 4u << 20);
    if (uint32_t freeb = c.arg(3)) c.write_u32(freeb, 4u << 20);
    return kOk;
}

uint32_t m_dd_createsurface(Cpu& c) {
    const uint32_t dev = c.arg(0), dsc = c.arg(1), pp = c.arg(2);
    if (!dev || !dsc || !pp) return kInvalidParam;
    Desc d;
    if (!desc_parse(c, dsc, d)) {
        jp("[ddraw] CreateSurface: dwSize=%u refuse (108 ou 124 attendu)", c.read_u32(dsc));
        return kInvalidParam;
    }
    const bool primary = (d.caps & DDSCAPS_PRIMARYSURFACE) != 0;
    const int w = primary ? g_devW : d.w;
    const int h = primary ? g_devH : d.h;
    if (w <= 0 || h <= 0) { jp("[ddraw] CreateSurface: %dx%d invalide", w, h); return kInvalidParam; }
    if (g_devBpp != 8 && g_devBpp != 32) return kGeneric;
    const int backs = primary ? std::min(std::max(d.back, 0), 2) : 0;

    uint32_t first = 0, prev = 0;
    for (int i = 0; i <= backs; ++i) {
        uint32_t caps;
        if (primary) caps = (i == 0) ? (DDSCAPS_PRIMARYSURFACE | DDSCAPS_FLIP | DDSCAPS_COMPLEX | DDSCAPS_PALETTE)
                                     : (DDSCAPS_BACKBUFFER | DDSCAPS_FLIP | DDSCAPS_PALETTE);
        else caps = d.caps | DDSCAPS_OFFSCREENPLAIN;
        const uint32_t px = (i == 0 && (d.flags & DDSD_LPSURFACE)) ? d.lpsurf : 0;
        const uint32_t obj = surface_new(w, h, g_devBpp, caps, px, px != 0);
        if (!obj) return kGeneric;
        if (!first) first = obj;
        if (prev) surf_link(prev, obj);
        prev = obj;
    }
    if (primary && backs > 0) surf_link(prev, first);       // circular flip chain
    if (primary) { g_primary = first; g_front = first; }
    // A backbuffer the guest created as its OWN object (DDSCAPS_BACKBUFFER,
    // usually with DDSCAPS_FLIP) belongs to the primary: m_sf_flip only walks
    // s->next, so without this link a Flip answered E_NOTIMPL and nothing was
    // shown. 0x40 (DDSCAPS_OFFSCREENPLAIN) is deliberately NOT treated as a
    // backbuffer -- it is what EMPIRES' 64x40 scratch surfaces ask for.
    if (!primary && g_primary && first && (d.caps & (DDSCAPS_BACKBUFFER | DDSCAPS_FLIP))) {
        Surface* p = surf_of(c, g_primary);
        if (p && !p->next) {
            surf_link(g_primary, first); surf_link(first, g_primary);   // circular, as a real chain
            jp("[ddraw] backbuffer 0x%08x rattache a la primaire 0x%08x", first, g_primary);
        }
    }
    c.write_u32(pp, first);
    // The CALLER names the guest function that owns this surface (Ghidra: it
    // is the one that also fills the minimap's silhouette fields), so a surface
    // seen in the log can be traced back to the code that draws it. The minimap
    // image is the 280x140 one created at 16 s.
    jp("[ddraw] CreateSurface %dx%dx%d caps=0x%x retour=%d -> 0x%08x caller=%08x",
       w, h, g_devBpp, d.caps, backs, first, guest_caller(c));
    return kOk;
}

// ---- IDirectDrawSurface ----------------------------------------------------
uint32_t m_sf_addattached(Cpu& c) {
    Surface* s = surf_of(c, c.arg(0));
    const uint32_t other = c.arg(1);
    if (!s || !other) return kInvalidParam;
    s->next = other;
    return kOk;
}
uint32_t m_sf_delattached(Cpu& c) {
    Surface* s = surf_of(c, c.arg(0));
    if (!s) return kInvalidParam;
    s->next = 0;
    return kOk;
}
// TEMP diag counters (delete with the lines that read them): how many Blt /
// BltFast / colour fills the guest issues in all. The in-match pointer service
// (Ghidra FUN_00508000) restores the saved patch with a Blt and draws the arrow
// with a BltFast (flags 0x11), so `blitfast=0` in the log means the guest never
// draws its own pointer at all, and the black box beside the port's arrow comes
// from one of the other two calls.
static uint64_t g_dbgBlt = 0, g_dbgBltFast = 0, g_dbgFill = 0;
// TEMP diag: the same two counts, but only for writes that land on the
// primary. `blit=` alone cannot say whether the game still paints the visible
// surface or has moved to an offscreen one.
static uint64_t g_dbgBltPrim = 0, g_dbgBltFastPrim = 0;
// Set once the guest BltFast's a KEYED sprite straight onto the primary: that
// is EMPIRES' own mouse pointer (Ghidra FUN_00508000, flags 0x11). The
// presenter reads it through ddraw_guest_pointer() so it stops drawing the
// port's marker beside it. (Definition moved above blit_rows, 2026-12-16.)

uint32_t m_sf_blt(Cpu& c) {
    Surface* d = surf_of(c, c.arg(0));
    if (!d) {                                   // TEMP diag: silent before
        static int nu = 0;
        if (nu < 8) { ++nu;
            jp("[ddraw] blit: surface DEST inconnue 0x%08x (src=0x%08x) caller=%08x%s",
               c.arg(0), c.arg(2), guest_caller(c), nu == 8 ? " (suite muette)" : ""); }
        return kInvalidParam;
    }
    ++g_dbgBlt;
    if (g_primary && c.arg(0) == g_primary) ++g_dbgBltPrim;
    const uint32_t dstrect = c.arg(1), srcobj = c.arg(2), srcrect = c.arg(3);
    const uint32_t flags = c.arg(4), fx = c.arg(5);
    if (flags & DDBLT_COLORFILL) {
        const uint32_t color = fx ? fill_colour(c, fx) : 0u;
        fill_rect(c, *d, dstrect, color);
        ++g_dbgFill;
        if (g_primary && c.arg(0) == g_primary) {
            static uint64_t fills = 0; ++fills;
            static int nf = 0;
            if (nf < 12) { ++nf;
                // The RECT is the point of this line: a small black fill that
                // follows the pointer is the "black box" the player sees, and a
                // full-screen one is a frame clear.
                int l = 0, t = 0, r = d->w, bb = d->h;
                if (dstrect) { l = (int)c.read_u32(dstrect); t = (int)c.read_u32(dstrect + 4);
                               r = (int)c.read_u32(dstrect + 8); bb = (int)c.read_u32(dstrect + 12); }
                jp("[ddraw] remplissage(couleur)=%06x rect=%d,%d-%d,%d sur primaire #%llu caller=%08x%s",
                   color & 0xFFFFFFu, l, t, r, bb, (unsigned long long)fills, guest_caller(c),
                   nf == 12 ? " (suite muette)" : "");
                if (nf <= 3)                       // which field the colour came from
                    jp("[ddraw] remplissage: dwSize=%u fx+2c=%06x fx+50=%06x retenu=%06x",
                       fx ? c.read_u32(fx) : 0u,
                       fx ? c.read_u32(fx + 0x2C) & 0xFFFFFFu : 0u,
                       fx ? c.read_u32(fx + 0x50) & 0xFFFFFFu : 0u,
                       color & 0xFFFFFFu); }
            if (present_on_fill()) present_primary(c, *d);   // see present_on_fill()
        }
        return kOk;
    }
    Surface* s = surf_of(c, srcobj);
    if (!s) { ++g_dropSurf;
        // Name the refusal: a Blt this port cannot map used to leave nothing in
        // the log, so "the game never blits the minimap" and "the port dropped
        // it" looked the same. The 2026-12-15 10:31 run shows the whole panel
        // correct except the minimap, whose composite in EMPIRES2.EXE
        // (FUN_0052ca30) IS a Blt with an explicit source surface: if that
        // source is not one of ours, this line says so and names the caller.
        static int ns = 0;
        if (ns < 8) { ++ns;
            jp("[ddraw] blit ANNULE: source 0x%08x inconnue (dst=0x%08x %dx%d) caller=%08x%s",
               srcobj, c.arg(0), d->w, d->h, guest_caller(c),
               ns == 8 ? " (suite muette)" : ""); }
        return kInvalidParam; }
    if (s->bpp != d->bpp) { ++g_dropBpp;
        static int nb = 0;
        if (nb < 8) { ++nb;
            jp("[ddraw] blit ANNULE: bpp %d -> %d (src 0x%08x %dx%d dst 0x%08x %dx%d) caller=%08x%s",
               s->bpp, d->bpp, srcobj, s->w, s->h, c.arg(0), d->w, d->h, guest_caller(c),
               nb == 8 ? " (suite muette)" : ""); }
        return kInvalidParam; }
    if (flags & ~(DDBLT_WAIT | DDBLT_KEYSRC)) { ++g_dropFlag; return notimpl(5, "IDirectDrawSurface::Blt (flags non gerees)"); }
    const bool keyed = (flags & DDBLT_KEYSRC) && s->ck;
    // TEMP diag: a SMALL blit onto the primary is the in-match pointer service
    // (Ghidra FUN_00508000: copy the saved patch back, then draw the arrow).
    // Only non-primary blits were named before, so these were invisible.
    // A SMALL, UNKEYED blit onto the primary is the pointer service RESTORING
    // the patch it saved before drawing the arrow (FUN_00508000: save the whole
    // primary, draw the keyed sprite at 0x03a08238, restore the patch at
    // 0x03a08102). It must not present. The 2026-12-13 log has the two writes
    // of one move 10 ms apart -- `blitfast PETIT` then `blit PETIT` -- and the
    // port presented BOTH (`Blt -> primaire caller=03a08102 : present`), so the
    // display alternated between "pointer drawn" and "pointer erased" at 60 Hz:
    // exactly the flicker the player reports while the cursor moves. Windows
    // scans video memory out continuously; a 21x24 write is not a repaint. The
    // DRAWN state is what stays on screen, the erase still happens in the
    // primary (so the next draw starts from a clean patch), and the next full
    // frame present shows the game's own picture.
    // D2_PRESENTRESTORE=1 restores the old "present every write" behaviour.
    bool skipPresent = false;
    if (g_primary && c.arg(0) == g_primary && dstrect) {
        const int dl = (int)c.read_u32(dstrect), dt = (int)c.read_u32(dstrect + 4);
        const int dr = (int)c.read_u32(dstrect + 8), db = (int)c.read_u32(dstrect + 12);
        if (dr - dl <= 64 && db - dt <= 64) {
            static const bool keep = []{ const char* e = std::getenv("D2_PRESENTRESTORE");
                                         return e && e[0] == '1' && e[1] == 0; }();
            if (!keyed && !keep) skipPresent = true;
            static int np = 0;
            if (np < 12) { ++np;
                jp("[ddraw] blit PETIT sur primaire %d,%d-%d,%d src=0x%08x cle=%d caller=%08x%s%s",
                   dl, dt, dr, db, srcobj, keyed ? 1 : 0, guest_caller(c),
                   skipPresent ? " (pas de present)" : "",
                   np == 12 ? " (suite muette)" : ""); }
        }
    }
    // P3: colours belong to the palette the SOURCE was drawn with; the primary
    // rarely has one of its own, and last-bound-wins pairs a frame with whatever
    // palette was touched most recently.
    if (g_primary && c.arg(0) == g_primary && s->pal) g_devPal = s->pal;
    // Destination rect only bounds the copy: the source rect supplies the size.
    // Trace the blits that are NOT a frame present. EMPIRES paints its mouse
    // pointer from INTERFAC.DRS with small keyed blits, and until now only the
    // primary blit was logged, so the log could not say whether that paint
    // happens at all. Bounded to 24 lines: a normal frame shows a handful.
    if (!(g_primary && c.arg(0) == g_primary)) {
        static int nblt = 0;
        if (nblt < 24) { ++nblt;
            jp("[ddraw] blit 0x%08x -> 0x%08x source %dx%d cle=%d caller=%08x%s",
               srcobj, c.arg(0), s->w, s->h, keyed ? 1 : 0, guest_caller(c),
               nblt == 24 ? " (suite muette)" : ""); }
    }
    // Windows' contract: with lpSrcRect NULL the copy SIZE comes from the DEST
    // rect. The port used the source SURFACE size instead, so a patch meant for
    // 624,443 x 21x24 was taken from the whole 800x600 primary and written at
    // 624,443 -- the double-drawn sprites, the broken HUD strip and the
    // staircase of tiles in the 2026-12-13 screenshots. Only the size is taken;
    // a size mismatch is not stretched (the smaller of the two wins).
    // D2_BLTRECT=1 logs each mismatched call, D2_BLTRECT=0 keeps the old
    // behaviour, unset = fix on and quiet.
    int fw = 0, fh = 0;
    {
        static const int rs = []{ const char* e = std::getenv("D2_BLTRECT");
                                  return (e && e[0] == '0' && e[1] == 0) ? 0 : (e ? 1 : 2); }();
        if (rs && !srcrect && dstrect) {
            fw = (int)c.read_u32(dstrect + 8) - (int)c.read_u32(dstrect);
            fh = (int)c.read_u32(dstrect + 12) - (int)c.read_u32(dstrect + 4);
            if (fw <= 0 || fh <= 0) { fw = fh = 0; }
            static int nrt = 0;
            if (rs == 1 && nrt < 24 && fw && (fw != s->w || fh != s->h)) { ++nrt;
                jp("[ddraw] bltrect: dst=%dx%d src=%dx%d (lpSrcRect NULL) caller=%08x%s",
                   fw, fh, s->w, s->h, guest_caller(c), nrt == 24 ? " (suite muette)" : ""); }
        }
    }
    blit_rows(c, *d, *s, dstrect ? (int)c.read_u32(dstrect) : 0,
              dstrect ? (int)c.read_u32(dstrect + 4) : 0, srcrect, keyed, s->ckLo, fw, fh);
    if (g_primary && c.arg(0) == g_primary && !skipPresent) note_primary_present(c, *d, "Blt");
    return kOk;
}
uint32_t m_sf_bltbatch(Cpu&) { return notimpl(6, "IDirectDrawSurface::BltBatch"); }
uint32_t m_sf_bltfast(Cpu& c) {
    Surface* d = surf_of(c, c.arg(0));
    Surface* s = surf_of(c, c.arg(3));
    ++g_dbgBltFast;
    if (g_primary && c.arg(0) == g_primary) ++g_dbgBltFastPrim;
    if (!d || !s) {                             // TEMP diag: silent before
        static int nu = 0;
        if (nu < 8) { ++nu;
            jp("[ddraw] blitfast: surface inconnue dest=0x%08x src=0x%08x (%d,%d) caller=%08x%s",
               c.arg(0), c.arg(3), (int)c.arg(1), (int)c.arg(2), guest_caller(c),
               nu == 8 ? " (suite muette)" : ""); }
        return kInvalidParam;
    }
    if (s->bpp != d->bpp) return kInvalidParam;
    const uint32_t flags = c.arg(5);
    if (flags & ~(DDBLTFAST_WAIT | DDBLTFAST_SRCCOLORKEY))
        return notimpl(7, "IDirectDrawSurface::BltFast (flags non gerees)");
    const bool keyed = (flags & DDBLTFAST_SRCCOLORKEY) && s->ck;
    // (2026-12-16) the guest-pointer flag is now set by note_guest_cursor in
    // blit_rows: a keyed blit to the primary alone also matched unit sprites.
    if ((flags & DDBLTFAST_SRCCOLORKEY) && !s->ck) {   // TEMP diag: the black box
        static int nok = 0;
        if (nok < 3) { ++nok;
            jp("[ddraw] blitfast: cle DEMANDEE mais absente sur src=0x%08x caller=%08x%s",
               c.arg(3), guest_caller(c), nok == 3 ? " (suite muette)" : ""); } }
    // TEMP diag: the pointer service draws the arrow with this slot. Naming the
    // first few (and the colour-key state) tells a black box from a missing one.
    if (g_primary && c.arg(0) == g_primary) {
        static int nfp = 0;
        if (nfp < 8) { ++nfp;
            int sl = 0, st = 0, sr = s->w, sb = s->h;
            if (c.arg(4)) { sl = (int)c.read_u32(c.arg(4)); st = (int)c.read_u32(c.arg(4) + 4);
                            sr = (int)c.read_u32(c.arg(4) + 8); sb = (int)c.read_u32(c.arg(4) + 12); }
            jp("[ddraw] blitfast PETIT sur primaire %d,%d src=%d,%d-%d,%d flags=0x%x ck=%d srcsu=0x%08x caller=%08x%s",
               (int)c.arg(1), (int)c.arg(2), sl, st, sr, sb, flags, s->ck ? 1 : 0,
               c.arg(3), guest_caller(c), nfp == 8 ? " (suite muette)" : ""); }
    }
    if (g_primary && c.arg(0) == g_primary && s->pal) g_devPal = s->pal;   // P3
    if (!(g_primary && c.arg(0) == g_primary)) {
        static int nbf = 0;
        if (nbf < 12) { ++nbf;
            jp("[ddraw] blitfast 0x%08x -> 0x%08x source %dx%d cle=%d caller=%08x%s",
               c.arg(3), c.arg(0), s->w, s->h, keyed ? 1 : 0, guest_caller(c),
               nbf == 12 ? " (suite muette)" : ""); }
    }
    blit_rows(c, *d, *s, (int)c.arg(1), (int)c.arg(2), c.arg(4), keyed, s->ckLo);
    if (g_primary && c.arg(0) == g_primary) note_primary_present(c, *d, "BltFast");
    return kOk;
}
// Read by the presenter (src/platform/vita_present.cpp). Once the guest paints
// its own keyed pointer, a second arrow at the stick position only makes the
// two swap places, which is what the player sees as flicker.
extern "C" int ddraw_guest_pointer(void) {
    if (g_guestPtr && g_guestCursorMs && guest_now_ms() - g_guestCursorMs > 2000ull) {
        g_guestPtr = 0; g_guestPtrHits = 0;   // no cursor blit for 2 s: the guest shows no own cursor
    }
    return g_guestPtr;
}
extern "C" int ddraw_guest_cursor_shown(void) { return g_screenCursorValid ? g_gameCursorShown : 1; }
uint32_t m_sf_enumattached(Cpu&) { return notimpl(9, "IDirectDrawSurface::EnumAttachedSurfaces"); }
uint32_t m_sf_enumoverlay(Cpu&) { return notimpl(10, "IDirectDrawSurface::EnumOverlayZOrders"); }
uint32_t m_sf_flip(Cpu& c) {
    Surface* s = surf_of(c, c.arg(0));
    if (!s) return kInvalidParam;
    if (!s->next) {
        // No backbuffer chain: a real driver flips a single-buffered surface by
        // presenting it. EMPIRES builds its 800x600 work surface as
        // DDSCAPS_OFFSCREENPLAIN (0x40) and blits into the primary, so a chain
        // may never exist; answering E_NOTIMPL here only tells the guest its
        // device is broken.
        present_primary(c, *s);
        return kOk;
    }
    g_front = s->next;                    // the chain is circular: next becomes visible
    if (Surface* f = surf_of(c, g_front)) present_surface(*f);
    if (g_ops.on_frame) g_ops.on_frame(c);
    if (g_flips == 1u || (g_flips & 255u) == 0u)
        jp("[ddraw] Flip #%llu -> surface 0x%08x (%llu verrous, %llu blits) caller=%08x",
           g_flips, g_front, g_locks, g_blts, guest_caller(c));
    return kOk;
}
uint32_t m_sf_getattached(Cpu& c) {
    Surface* s = surf_of(c, c.arg(0));
    const uint32_t capsva = c.arg(1), pp = c.arg(2);
    if (!s || !pp) return kInvalidParam;
    const uint32_t want = capsva ? c.read_u32(capsva) : 0;
    if ((want & (DDSCAPS_BACKBUFFER | DDSCAPS_FLIP)) && s->next) {
        c.write_u32(pp, s->next);
        return kOk;
    }
    c.write_u32(pp, 0);
    return notimpl(12, "IDirectDrawSurface::GetAttachedSurface (caps non couvertes)");
}
uint32_t m_sf_getbltstatus(Cpu&) { return kOk; }          // never busy: blits are synchronous
uint32_t m_sf_getcaps(Cpu& c) {
    Surface* s = surf_of(c, c.arg(0));
    const uint32_t p = c.arg(1);
    if (!s || !p) return kInvalidParam;
    c.write_u32(p, s->caps);
    return kOk;
}
// GetClipper(this, ppclipper): EMPIRES2.EXE asks for it from its 33 ms
// in-match service (Ghidra 0x00508000 -> `call [app[0x49]]+0x3c`), the same
// service that polls the pointer and blits the cursor sprite. The guest
// accepts EXACTLY ONE failure code as benign -- `cmp eax,-0x7789fdc8`, i.e.
// 0x88760238 DDERR_NOCLIPPERATTACHED -- and it accepts no other: our old
// E_NOTIMPL hit `if (ret != 0) { app[0x52] = ret; return; }`, which skipped
// the cursor blit, the surface restore and the `app[0x4b] = 1` that the next
// turn tests. Nothing is attached here (SetClipper accepts and drops the
// object), so NULL + "no clipper attached" is both truthful and the answer
// the guest is written to handle. Logged on the first calls only.
uint32_t m_sf_getclipper(Cpu& c) {
    const uint32_t pp = c.arg(1);
    if (pp) c.write_u32(pp, 0);                 // *ppclipper = none
    static int n = 0;
    if (n < 3) { ++n;
        jp("[ddraw] GetClipper -> DDERR_NOCLIPPERATTACHED caller=%08x%s",
           guest_caller(c), n == 3 ? " (suite muette)" : ""); }
    // TEMP diag (one line per 10 s of guest clock): the CALL RATE of this slot
    // is the rate of EMPIRES' 33 ms in-match service (FUN_00508000), the only
    // code that reads its mouse buttons. ~3 per 10 s means that service is
    // nearly stopped -- or that it failed the GetClipper call before and the
    // 2026-12-13 log (line 16363) caught it doing that once at 317 s -- and
    // looks nowhere else. Delete with the counter.
    { static uint32_t n10 = 0, t0 = 0; ++n10;
      const uint32_t now = g_ops.tick_ms ? g_ops.tick_ms(c) : 0u;
      if (now && !t0) t0 = now;
      else if (now && (uint32_t)(now - t0) >= 10000u) { t0 = now;
          jp("[ddraw] GetClipper: appels=%u par 10 s (service 33 ms du jeu) ; blit=%llu blitfast=%llu remplissages=%llu | primaire=%llu/%llu | present=%llu identiques=%llu pompe=%llu glisse=%llu/%llu noires=%llu plein=%llu gros=%llu petit=%llu partiels=%llu complets=%llu pleinp=%llu", n10,
             (unsigned long long)g_dbgBlt, (unsigned long long)g_dbgBltFast,
             (unsigned long long)g_dbgFill,
             (unsigned long long)g_dbgBltPrim, (unsigned long long)g_dbgBltFastPrim,
             g_presN, g_presSame, g_preBnd,
             g_selfDn, g_selfUp, g_presBlack,
             g_primFull, g_primBig, g_primSmall, g_presPart, g_presFull, g_preFullD);
          jp("[ddraw] refus: rect=%llu dest=%llu surf=%llu bpp=%llu flag=%llu soi=%llu mini=%llu (10 s)",
             g_dropRect, g_dropDest, g_dropSurf, g_dropBpp, g_dropFlag, g_selfAny, g_trMini);
          // THE MINIMAP SURFACE (section 41.18). The guest creates a 280x140
          // 8bpp surface at 16 s and the port never copies it, so the diamond
          // on the panel stays black. `nz=` counts its non-zero pixels: nz=0
          // means the guest itself never paints the minimap (its own bail,
          // before any copy), nz>0 means the picture exists in memory and the
          // port drops it. Nothing is invented: this only reads the surface.
          // The old EMPIRES2.EXE composite-verdict globals do not apply to
          // The Age of Kings; this log only reports the surface's own pixels.
          for (Surface& ms : g_surf) {
              if (!ms.alive || !ms.px || ms.w < 200 || ms.w > 400 || ms.h < 80 || ms.h > 220) continue;
              uint8_t* mp = g_cpu ? (uint8_t*)g_cpu->hostptr(ms.px, (uint32_t)ms.pitch * (uint32_t)ms.h) : nullptr;
              if (!mp) continue;
              int nz = 0, n = 0;
              for (int yy = 0; yy < ms.h; yy += 4)
                  for (int xx = 0; xx < ms.w; xx += 4) {
                      if (mp[(size_t)yy * ms.pitch + (size_t)xx * (size_t)(ms.bpp / 8)]) ++nz;
                      ++n; }
              jp("[ddraw] mini: surf=%dx%d %dbpp nz=%d/%d",
                 ms.w, ms.h, ms.bpp, nz, n);
              break; }
          // WHICH SURFACE IS THE MINIMAP, AND WHO HOLDS IT (temporary). The
          // vtable search of the 14:44 build found no object (the tables at
          // 0x0054e2a0/0x00550c90 are not the object's vptr), so this names the
          // surfaces themselves instead: once per run, at 60 s, one line per
          // live surface with its non-zero pixels, then the place where the
          // guest stores the 280x140 surface pointer (the image object keeps
          // it at +0x3c, Ghidra FUN_0052ca30). Guest address = ghidra -
          // 0x400000 + 0x3900000. Revert: delete this block.
          {
              static int did = 0;
              if (!did && g_cpu && now > 60000u) {
                  did = 1;
                  int shown = 0;
                  for (Surface& q : g_surf) {
                      if (!q.alive || !q.px || !q.pitch || !q.h || shown >= 16) continue;
                      uint8_t* qp = (uint8_t*)g_cpu->hostptr(q.px, (uint32_t)q.pitch * (uint32_t)q.h);
                      if (!qp) continue;
                      const uint32_t n = (uint32_t)q.pitch * (uint32_t)q.h;
                      uint32_t nz = 0, tot = 0;
                      for (uint32_t i = 0; i < n; i += 7u) { ++tot; if (qp[i]) ++nz; }
                      jp("[ddraw] surf: obj=%08x %dx%d %dbpp caps=0x%x hdc=%08x nz=%u/%u",
                         q.obj, q.w, q.h, q.bpp, q.caps, q.hdc, nz, tot);
                      ++shown;
                  }
                  uint32_t mva = 0;
                  for (Surface& q : g_surf) if (q.alive && q.w == 280 && q.h == 140) mva = q.obj;
                  uint32_t miniImg = 0;
                  if (mva) {
                      static uint8_t s2[65536];
                      int hits = 0;
                      for (uint32_t a = 0x03900000u; a < 0x06000000u && hits < 8; a += 65536u) {
                          if (!g_cpu->read(a, s2, sizeof s2)) continue;
                          for (uint32_t i = 0; i + 4 <= sizeof s2 && hits < 8; i += 4) {
                              uint32_t v; std::memcpy(&v, s2 + i, 4);
                              if (v != mva) continue;
                              const uint32_t at = a + i;
                              uint8_t fb[0x40];
                              if (at < 0x3cu || !g_cpu->read(at - 0x3cu, fb, sizeof fb)) {
                                  jp("[ddraw] mini ref: %08x (contexte illisible)", at); ++hits; continue; }
                              auto dw = [&](uint32_t off) { uint32_t x = 0; std::memcpy(&x, fb + off, 4); return x; };
                              jp("[ddraw] mini ref: %08x -> image=%08x vt=%08x [28]=%d [2c]=%d [30]=%d [34]=%d",
                                 at, at - 0x3cu, dw(0), (int)dw(0x28), (int)dw(0x2c), (int)dw(0x30), (int)dw(0x34));
                              if (!miniImg) miniImg = at - 0x3cu;
                              ++hits;
                          }
                      }
                      if (!hits) jp("[ddraw] mini ref: le pointeur 0x%08x n'est stocke nulle part", mva);
                  }
                  // THE OBJECT'S OWN FIELDS (temporary, 2026-12-15 17:33). The
                  // vtable scan found nothing even with the right guest value
                  // 0x03a4d2a8 (17:10 run): the object is not in
                  // 0x03900000..0x06000000, where the sound buffers at
                  // 0x079d0000 prove the heap goes higher. So this scan looks
                  // for the IMAGE pointer instead -- the address the `mini ref`
                  // line above just recovered from the surface pointer (image =
                  // that slot - 0x3c), which FUN_004f3ab0 keeps at diam_map+0x168.
                  // FUN_004f3ab0 bails when [8], [0x5a], [0x1c] or [0x1b] is 0;
                  // the tile loop needs [0x3e]/[0x3f]/[0x4a]/[0x4b]. Offsets are
                  // BYTES here (Ghidra indexes an int*, so [8] is 0x20).
                  // One line names the zero field. Revert: delete.
                  if (miniImg) {
                      static uint8_t s3[65536];
                      bool found = false;
                      for (uint32_t a = 0x03900000u; a < 0x0a000000u && !found; a += 65536u) {
                          if (!g_cpu->read(a, s3, sizeof s3)) continue;
                          for (uint32_t i = 0; i + 4 <= sizeof s3 && !found; i += 4) {
                              uint32_t v; std::memcpy(&v, s3 + i, 4);
                              if (v != miniImg) continue;
                              if (a + i < 0x168u) continue;
                              const uint32_t base = a + i - 0x168u;
                              uint8_t bb[0x180];
                              if (!g_cpu->read(base, bb, sizeof bb)) continue;
                              auto bw = [&](uint32_t off) { uint32_t x = 0; std::memcpy(&x, bb + off, 4); return x; };
                              const uint32_t img = bw(0x168);
                              uint32_t i0 = 0, i6 = 0, i7 = 0, i3c = 0;
                              uint8_t ib[0x40];
                              if (img && g_cpu->read(img, ib, sizeof ib)) {
                                  std::memcpy(&i0, ib, 4);
                                  std::memcpy(&i6, ib + 0x18, 4);
                                  std::memcpy(&i7, ib + 0x1c, 4);
                                  std::memcpy(&i3c, ib + 0x3c, 4);
                              }
                              jp("[ddraw] mini objet: base=%08x [8]=%08x [1b]=%08x [1c]=%08x [5a]=%08x [3e]=%08x [3f]=%08x [4a]=%08x [4b]=%08x [10]=%08x [41]=%08x [e]=%08x image=[0]=%08x [6]=%d [7]=%d [3c]=%08x",
                                 base, bw(0x20), bw(0x6c), bw(0x70), img, bw(0xf8), bw(0xfc),
                                 bw(0x128), bw(0x12c), bw(0x40), bw(0x104), bw(0x38),
                                 i0, (int)i6, (int)i7, i3c);
                              found = true;
                          }
                      }
                      if (!found) jp("[ddraw] mini objet: aucun objet ne tient l'image %08x a +0x168", miniImg);
                  }
              }
          }
          g_trMini = 0;
          g_dropRect = 0; g_dropDest = 0; g_dropSurf = 0;
          g_dropBpp = 0; g_dropFlag = 0; g_selfAny = 0;
          g_presN = 0; g_presSame = 0; g_presSigN = 0; g_preBnd = 0;
          g_selfDn = 0; g_selfUp = 0; g_presBlack = 0;
          g_primFull = 0; g_primBig = 0; g_primSmall = 0;
          g_presPart = 0; g_presFull = 0; g_preFullD = 0; n10 = 0; } }
    return 0x88760238u;                         // DDERR_NOCLIPPERATTACHED
}
uint32_t m_sf_getcolorkey(Cpu& c) {
    Surface* s = surf_of(c, c.arg(0));
    const uint32_t flags = c.arg(1), p = c.arg(2);
    if (!s || !p) return kInvalidParam;
    if (flags & 1u) { c.write_u32(p, s->ckLo); c.write_u32(p + 4, s->ckHi); return kOk; }
    return kInvalidParam;
}
// GetDC: EMPIRES2.EXE pushes TWO words at every one of its 23 call sites
// (0x43dcb2 `push &renderer->hdc`, 0x43dcb3 `push surface`), i.e. this + one
// out-parameter. The registration's nparams=1 (argc=2 -> esp_add 12) already
// matches, so only the answer changes here, not the frame.
//
// The surface involved is AOE's screen buffer, created at 0x43dd57 with
// ddsCaps 0x40 or 0x840 = DDSCAPS_OFFSCREENPLAIN (|SYSTEMMEMORY): memory
// backed, where Windows guarantees GetDC succeeds. Returning E_NOTIMPL made
// every caller drop its whole GDI block (0x40a9ba `je 0x40abbf` jumps past
// TextOutA and past ReleaseDC), so the guest saw "no DC" where the real API
// would have given it one.
//
// What it draws with the handle (SelectObject, SetBkMode, SetTextColor,
// TextOutA, SelectClipRgn, MoveToEx/LineTo) is not rasterized by this port:
// the handle is a placeholder, so the pixels keep whatever the engine's own
// blits put there. The point is that the guest stays on its normal path.
uint32_t m_sf_getdc(Cpu& c) {
    Surface* s = surf_of(c, c.arg(0));
    const uint32_t phdc = c.arg(1);
    if (!s || !phdc) return kInvalidParam;
    if (!s->hdc) s->hdc = 0x87000300u + (uint32_t)(s - g_surf.data());
    c.write_u32(phdc, s->hdc);
    return kOk;
}
// GDI text target: the surface that owns this DC, its pixels and its palette.
// EMPIRES draws every menu label with TextOutA on the DC of an OFFSCREEN
// surface (Ghidra: FUN_00511b00 takes the HDC as its second argument), so a
// text rasteriser must write into THAT surface: the guest blits it afterwards
// and the label lands in the right place. nullptr for a DC this module never
// handed out. pal_out receives the 256 B,G,R,0 entries in use (zero when the
// surface carries no palette).
// Which table ddraw_dc_target() last handed to a text drawer: 0 none,
// 1 the DDraw table, 2 the GDI table, 3 the last presented frame's table.
static int g_mapSrc = 0;

extern "C" uint8_t* ddraw_dc_target(uint32_t hdc, int* w, int* h, int* pitch, int* bpp,
                                    uint8_t* pal_out) {
    if (!hdc || !g_cpu) return nullptr;
    for (Surface& s : g_surf) {
        if (!s.alive || s.hdc != hdc || !s.px) continue;
        if (w) *w = s.w;
        if (h) *h = s.h;
        if (pitch) *pitch = s.pitch;
        if (bpp) *bpp = s.bpp;
        if (pal_out) {
            std::memset(pal_out, 0, 1024);
            if (s.bpp == 8) {
                int src = 0, filled = 0;
                // Map with the PRIMARY's table, not this surface's: the guest
                // blits these pixels into the primary, so the primary's palette
                // decides what each index LOOKS like. The 2026-12-09 log shows
                // the mismatch in one screen: `palette ecran: source=GDI` for the
                // presented frame while `[gdi] texte: palette de mapping
                // source=DDraw` mapped the label -- so 'Single Player' was
                // written as idx=18, a colour of the OTHER table.
                // The table of the last PRESENTED frame wins: those are the exact
                // entries on screen, so the index chosen for a colour LOOKS like
                // that colour. The 2026-12-09 log still mapped 'Single Player'
                // (couleur=01cfca, yellow) to idx=18 of the DDraw table while the
                // frame was presented with the GDI one -- the brown menu text.
                // A COMPLETE table only. The 2026-12-15 12:12 run painted
                // the SAME white tooltip magenta on one frame and navy on the
                // next: the last presented frame's table was a PARTIAL one
                // with no white entry, so nearest(0xffffff) landed on an
                // unrelated colour. A table with fewer than 192 valid entries
                // is skipped in favour of the screen table; the partial table
                // is the last resort.
                if (g_lastPalOn && pal_count(g_lastPal) >= 192) {
                    std::memcpy(pal_out, g_lastPal, 1024); src = 3;
                } else {
                    const uint8_t* pe = screen_entries_for(primary_pal_handle(), &src, &filled);
                    if (pe) std::memcpy(pal_out, pe, 1024);
                    else if (g_lastPalOn) { std::memcpy(pal_out, g_lastPal, 1024); src = 3; }
                }
                g_mapSrc = src;
                std::memcpy(g_mapPal, pal_out, 1024); g_mapPalOn = 1;
                // Bounded trace: which table the text colour was mapped with.
                static int nlog = 0;
                if (nlog < 4) { ++nlog;
                    jp("[gdi] texte: palette de mapping source=%s trous=%d",
                       src == 3 ? "derniere image" : src == 2 ? "GDI" : src == 1 ? "DDraw" : "aucune", filled); }
            }
        }
        return (uint8_t*)g_cpu->hostptr(s.px, (uint32_t)s.pitch * (uint32_t)s.h);
    }
    return nullptr;
}
// THE OTHER COMPLETE TABLE the screen can switch to (2026-12-15 "tooltip still
// showing crazy colours"). Two complete tables alternate in this guest -- the
// log prints `palette 800x600: entrees non nulles=254/256 e16=080800` and, two
// seconds later, `=255/256 e16=e3f7ff` -- and each puts WHITE at a different
// index (`texte: blanc -> idx=15` then `idx=255`). GDI text is painted ONCE
// into a surface, so an index that is white in the table of that moment is
// MAGENTA in the other one, and that is exactly what the player sees.
// The drawer asks for this second table and picks an index that is right in
// BOTH (src/runtime/gdi_text.cpp, nearest()). Returns 1 and fills 256 B,G,R,0
// entries when such a table exists, 0 otherwise.
extern "C" int ddraw_text_alt_pal(uint8_t* out) {
    if (!out) return 0;
    std::memset(out, 0, 1024);
    if (g_mapSrc == 3) {                       // mapped with the last frame: the other is the primary's
        const uint8_t* pe = screen_entries_for(primary_pal_handle(), nullptr, nullptr);
        if (pe && pal_count(pe) >= 192) { std::memcpy(out, pe, 1024); return 1; }
        return 0;
    }
    if (g_mapSrc && g_lastPalOn && pal_count(g_lastPal) >= 192) {
        std::memcpy(out, g_lastPal, 1024); return 1; }
    return 0;
}
// A GDI drawing call (TextOutA / BitBlt) has just written into this DC's
// surface. On Windows the DC of the primary IS the screen, so the paint shows
// at once; here only a guest present (Blt/Flip/Unlock) reaches the display.
// The 2026-12-11 log shows what that costs: AoE drew every main-menu label
// with TextOutA at 58-61 s, then went idle in GetMessageA, and the screen kept
// the 55 s frame -- with the port's own on-screen log panel composited over
// it -- for the next 220 s. Presenting the primary after such a paint caps at
// 60/s through present_primary(). An offscreen target only writes one log
// line: the guest still has to blit it, which is what its own code does.
extern "C" void ddraw_gdi_painted(uint32_t hdc) {
    if (!hdc || !g_cpu) return;
    for (Surface& s : g_surf) {
        if (!s.alive || s.hdc != hdc || !s.px) continue;
        const bool prim = g_primary != 0 && s.obj == g_primary;
        static int nlog = 0;
        if (nlog < 4) { ++nlog;
            // surf=/prim= print the two OBJECT ADDRESSES: without them the log
            // cannot say which surface a DC belongs to after a resolution
            // change recycles a table slot (the 2026-12-11 run draws the menu
            // on an 800x600 surface that is "hors-primaire" while its hdc
            // index names the primary created two seconds before).
            jp("[ddraw] gdi: dessin sur %s %dx%d hdc=0x%08x surf=0x%08x prim=0x%08x%s",
               prim ? "PRIMAIRE" : "hors-primaire", s.w, s.h, hdc, s.obj, g_primary,
               prim ? " (presente aussitot)" : " (le jeu doit encore bliter)"); }
        if (!prim || !present_on_write() || !gdi_present_on() || !g_ops.present) return;
        present_primary(*g_cpu, s);
        return;
    }
}
uint32_t m_sf_getflipstatus(Cpu&) { return kOk; }         // CANFLIP: the flip is done
uint32_t m_sf_getoverlaypos(Cpu&) { return notimpl(19, "IDirectDrawSurface::GetOverlayPosition"); }
uint32_t m_sf_getpalette(Cpu& c) {
    Surface* s = surf_of(c, c.arg(0));
    const uint32_t pp = c.arg(1);
    if (!s || !pp) return kInvalidParam;
    const uint32_t p = s->pal ? s->pal : g_devPal;
    c.write_u32(pp, p);
    return p ? kOk : kGeneric;
}
uint32_t m_sf_getpixelformat(Cpu& c) {
    Surface* s = surf_of(c, c.arg(0));
    const uint32_t p = c.arg(1);
    if (!s || !p) return kInvalidParam;
    pixfmt_write(c, p, s->bpp);
    return kOk;
}
uint32_t m_sf_getdesc(Cpu& c) {
    Surface* s = surf_of(c, c.arg(0));
    const uint32_t p = c.arg(1);
    if (!s || !p) return kInvalidParam;
    desc_fill(c, p, *s);
    return kOk;
}
uint32_t m_sf_initialize(Cpu&) { return kOk; }
uint32_t m_sf_islost(Cpu&) { return 0u; }                 // FALSE: memory is ours and never lost
uint32_t m_sf_lock(Cpu& c) {
    Surface* s = surf_of(c, c.arg(0));
    const uint32_t rect = c.arg(1), dsc = c.arg(2);
    if (!s || !dsc) return kInvalidParam;
    const uint32_t size = c.read_u32(dsc);
    if (size != 108u && size != 124u) return kInvalidParam;
    desc_fill(c, dsc, *s);
    if (rect) {
        const int l = (int)c.read_u32(rect), t = (int)c.read_u32(rect + 4);
        c.write_u32(dsc + 0x24, s->px + (uint32_t)(t * s->pitch + l * (s->bpp / 8)));
    }
    ++s->locks;
    ++g_locks;
    // 2026-12-16: log the FIRST Lock of every surface (24 surfaces max). The
    // 08:48 log had no Lock line for the 280x140 minimap surface at all, so it
    // is never locked; this list names the surfaces the game DOES lock (and
    // with which caller), which says where the diamond map draws.
    { static uint32_t seenObj[24]; static int nseen = 0;
        bool isNew = true;
        for (int i = 0; i < nseen; ++i) if (seenObj[i] == s->obj) { isNew = false; break; }
        if (isNew && nseen < 24) { seenObj[nseen++] = s->obj;
            jp("[ddraw] lock vu surf=%08x %dx%d px=%08x caller=%08x%s",
               s->obj, s->w, s->h, s->px, guest_caller(c), nseen == 24 ? " (suite muette)" : ""); } }
    if (s->w == 280 && s->h == 140) { static int nl = 0;
        if (nl < 24) { ++nl;
            jp("[ddraw] mini: lock surf=%08x %dx%d px=%08x caller=%08x%s",
               c.arg(0), s->w, s->h, s->px, guest_caller(c), nl == 24 ? " (suite muette)" : ""); } }
    if (g_locks <= 4u)
        jp("[ddraw] Lock #%llu -> 0x%08x (%dx%d, pitch %d) surf=0x%08x caller=%08x",
           g_locks, s->px, s->w, s->h, s->pitch, c.arg(0), guest_caller(c));
    if (g_lockBudget > 0) { --g_lockBudget;
        int l = -1, t = -1, r = -1, b = -1;
        if (rect) { l = (int)c.read_u32(rect); t = (int)c.read_u32(rect + 4);
                    r = (int)c.read_u32(rect + 8); b = (int)c.read_u32(rect + 12); }
        jp("[ddraw] lock surf=0x%08x %dx%d pas=%d px=0x%08x rect=(%d,%d,%d,%d) caller=%08x",
           c.arg(0), s->w, s->h, (int)s->pitch, s->px, l, t, r, b, guest_caller(c)); }
    return kOk;
}
// ReleaseDC(this, hdc): the same two pushes as GetDC (0x43dcef `push hdc`,
// 0x43dcf0 `push this`), so the 12-byte cleanup is unchanged. Nothing to
// flush: the handle was never more than a placeholder owned by this file.
uint32_t m_sf_releasedc(Cpu& c) {
    Surface* s = surf_of(c, c.arg(0));
    if (!s || !c.arg(1)) return kInvalidParam;
    return kOk;
}
uint32_t m_sf_restore(Cpu&) { return kOk; }               // never lost, nothing to restore
uint32_t m_sf_setclipper(Cpu& c) {
    if (!surf_of(c, c.arg(0))) return kInvalidParam;
    // Full-screen exclusive: every surface covers the whole display, so a clip
    // list cannot remove anything a guest would notice. Accepted, not applied.
    return kOk;
}
// SetColorKey(this, flags, lpDDColorKey): the key that makes a sprite's
// background transparent. ddraw.h DDCKEY_* says WHERE the key applies --
// COLORSPACE 0x1, DESTBLT 0x2, DESTOVERLAY 0x4, SRCOVERLAY 0x8, SRCBLT 0x10 --
// and an application sets the source key of a sprite with SRCBLT (0x10), often
// with COLORSPACE too. This used to accept the key ONLY when bit 0 was set and
// CLEAR the key otherwise, so a `DDCKEY_SRCBLT` call wiped the transparent
// colour. EMPIRES then BltFast'ed its mouse pointer with flags 0x11
// (SRCCOLORKEY|WAIT) against a surface with no key, and every pixel of the
// 21x24 sprite reached the screen: the black box that follows the arrow. Any
// non-NULL key is now stored, and NULL clears it, as the real API does.
uint32_t m_sf_setcolorkey(Cpu& c) {
    Surface* s = surf_of(c, c.arg(0));
    const uint32_t flags = c.arg(1), p = c.arg(2);
    if (!s) return kInvalidParam;
    if (!p) { s->ck = 0; s->ckLo = s->ckHi = 0; }        // no key: opaque again
    else {
        const uint32_t lo = c.read_u32(p), hi = c.read_u32(p + 4);
        s->ck = (lo > hi) ? 0 : 1;                       // empty range = no transparency
        s->ckLo = lo; s->ckHi = hi;
    }
    static int nck = 0;                                  // TEMP diag: first calls only
    if (nck < 6) { ++nck;
        jp("[ddraw] SetColorKey surf=0x%08x flags=0x%x cles=%08x/%08x ck=%d caller=%08x%s",
           c.arg(0), flags, s->ckLo, s->ckHi, s->ck, guest_caller(c),
           nck == 6 ? " (suite muette)" : ""); }
    return kOk;
}
uint32_t m_sf_setoverlaypos(Cpu&) { return notimpl(30, "IDirectDrawSurface::SetOverlayPosition"); }
uint32_t m_sf_setpalette(Cpu& c) {
    Surface* s = surf_of(c, c.arg(0));
    const uint32_t p = c.arg(1);
    if (!s) return kInvalidParam;
    s->pal = p;
    g_devPal = p;              // one display, one palette: the last one bound wins
    { static int c5=0; if(c5<8){ ++c5; char m[160];                              // P5
        std::snprintf(m,sizeof m,"[ddraw] SetPalette surf=0x%08x pal=0x%08x (#%d) caller=%08x",
                      c.arg(0), p, c5, guest_caller(c)); jp("%s",m); } }
    if (g_primary && c.arg(0) == g_primary)                                      // P2
        if (Surface* ps = surf_of(c, g_primary)) present_primary(c, *ps);
    return kOk;
}
uint32_t m_sf_unlock(Cpu& c) {
    Surface* s = surf_of(c, c.arg(0));
    if (!s) return kInvalidParam;
    if (s->locks > 0) --s->locks;
    // The guest is done painting the visible surface: that is a frame, exactly
    // as a Flip would be. Only at the outermost unlock (locks==0).
    if (s->locks == 0 && g_primary && c.arg(0) == g_primary)
        note_primary_present(c, *s, "Unlock");
    return kOk;
}
uint32_t m_sf_updoverlay(Cpu&) { return notimpl(33, "IDirectDrawSurface::UpdateOverlay"); }
uint32_t m_sf_updoverlaydisp(Cpu&) { return notimpl(34, "IDirectDrawSurface::UpdateOverlayDisplay"); }
uint32_t m_sf_updoverlayz(Cpu&) { return notimpl(35, "IDirectDrawSurface::UpdateOverlayZOrder"); }

// ---- IDirectDrawPalette ----------------------------------------------------
uint32_t m_pal_getcaps(Cpu& c) {
    if (uint32_t p = c.arg(1)) c.write_u32(p, 0x00000001u);   // DDPCAPS_8BIT
    return kOk;
}
uint32_t m_pal_getentries(Cpu& c) {
    Palette* p = pal_of(c, c.arg(0));
    const uint32_t base = c.arg(2), n = c.arg(3), dst = c.arg(4);
    if (!p || !dst) return kInvalidParam;
    for (uint32_t i = 0; i < n && base + i < 256u; ++i) {
        uint8_t e[4] = { p->e[(base + i) * 4 + 2], p->e[(base + i) * 4 + 1],
                         p->e[(base + i) * 4 + 0], 0 };        // back to R,G,B,flags
        c.write(dst + i * 4, e, 4);
    }
    return kOk;
}
uint32_t m_pal_initialize(Cpu&) { return kOk; }
uint32_t m_pal_setentries(Cpu& c) {
    Palette* p = pal_of(c, c.arg(0));
    const uint32_t base = c.arg(2), n = c.arg(3), src = c.arg(4);
    if (!p || !src) return kInvalidParam;
    for (uint32_t i = 0; i < n && base + i < 256u; ++i) {
        uint8_t e[4];
        if (!c.read(src + i * 4, e, 4)) return kInvalidParam;
        p->e[(base + i) * 4 + 0] = e[2];     // B
        p->e[(base + i) * 4 + 1] = e[1];     // G
        p->e[(base + i) * 4 + 2] = e[0];     // R
        p->e[(base + i) * 4 + 3] = 0;
    }
    // Diagnose a BLACK SCREEN: our stored palette is what the presenter uses, so
    // the question is whether the GUEST sends colours at all. nz/firstnz/sum
    // describe the caller's array as it arrived; ret is the guest return
    // address (module+offset in crash.log), so the sender can be found in
    // Ghidra. All-zero here = the game filled a zeroed buffer (its palette
    // source is empty), non-zero = the loss is on our side.
    // Revert: put back the one-line e0-only log.
    { static int c5=0; if(c5<24){ ++c5; char m[224];                              // P5
        uint32_t nz=0, firstnz=0xffffffffu, sum=0; uint8_t e0[3]={0,0,0};
        for(uint32_t i=0;i<n && base+i<256u;++i){ uint8_t e[4];
            if(!c.read(src+i*4,e,4)) break;
            if(i==0){ e0[0]=e[0]; e0[1]=e[1]; e0[2]=e[2]; }
            sum = sum*31u + (uint32_t)e[0]*7u + (uint32_t)e[1]*5u + (uint32_t)e[2];
            if(e[0]||e[1]||e[2]){ ++nz; if(firstnz==0xffffffffu) firstnz=i; } }
        const uint32_t ret = c.read_u32(c.reg(R_ESP));   // guest caller return address
        std::snprintf(m,sizeof m,
            "[ddraw] SetEntries pal=0x%08x base=%u n=%u e0=%02x%02x%02x nz=%u firstnz=%d sum=%08x ret=%08x (#%d)",
            c.arg(0), base, n, e0[0],e0[1],e0[2], nz, firstnz==0xffffffffu?-1:(int)firstnz, sum, ret, c5);
        jp("%s",m); } }
    if (g_primary && g_devPal && c.arg(0) == g_devPal)                            // P2
        if (Surface* ps = surf_of(c, g_primary)) present_primary(c, *ps);
    return kOk;
}

// ---- IDirectDrawClipper ----------------------------------------------------
// AOE's sequence (EMPIRES2.EXE RVA 0x3ccd9..0x3cd06): slot 4 CreateClipper,
// then clipper slot 8 SetHWnd(0, its hwnd), then SetClipper on the primary
// surface — already accepted as a no-op by this file, since a full-screen
// exclusive surface IS the whole display.
//
// The object exists so that binding has somewhere to live and the guest's
// error path stops firing. No clip list is kept: on this port every surface
// covers the entire display, so a list cannot hide anything, and inventing one
// would make GetClipList answer with geometry this file does not honour.
uint32_t m_clip_release(Cpu& c) {
    const uint32_t s = c.arg(0);
    if (!s) return 0;
    uint32_t r = c.read_u32(s + 12);
    if (r) --r;
    c.write_u32(s + 12, r);
    if (!r) { if (Clip* p = clip_of(c, s)) { p->alive = false; p->obj = 0; } }
    return r;
}
uint32_t m_clip_getcliplist(Cpu&) {
    return notimpl_clip(3, "IDirectDrawClipper::GetClipList (aucune liste conservee)");
}
uint32_t m_clip_gethwnd(Cpu& c) {
    Clip* k = clip_of(c, c.arg(0));
    const uint32_t pp = c.arg(1);
    if (!k || !pp) return kInvalidParam;
    c.write_u32(pp, k->hwnd);
    return kOk;
}
uint32_t m_clip_initialize(Cpu&) { return kOk; }   // one device, one display: nothing to bind
uint32_t m_clip_ischanged(Cpu& c) {
    Clip* k = clip_of(c, c.arg(0));
    const uint32_t pp = c.arg(1);
    if (!k || !pp) return kInvalidParam;
    // Nothing is stored, so nothing can have changed since the last look. FALSE
    // is the honest answer; TRUE would send the guest after a list this file
    // never keeps.
    c.write_u32(pp, 0);
    return kOk;
}
uint32_t m_clip_setcliplist(Cpu& c) {
    Clip* k = clip_of(c, c.arg(0));
    if (!k) return kInvalidParam;
    const uint32_t list = c.arg(1), flags = c.arg(2);
    static int once = 0;
    if (once++ < 1)
        jp("[ddraw] SetClipList(liste=0x%08x flags=0x%x) -> DD_OK, non appliquee (plein ecran : rien a rogner)",
           list, flags);
    return kOk;
}
uint32_t m_clip_sethwnd(Cpu& c) {
    Clip* k = clip_of(c, c.arg(0));
    if (!k) return kInvalidParam;
    k->hwnd = c.arg(2);
    static int once = 0;
    if (once++ < 1)
        jp("[ddraw] SetHWnd(hwnd=0x%08x) -> DD_OK (enregistre, non applique)", k->hwnd);
    return kOk;
}

// ---- entry points ----------------------------------------------------------
void build_vtables(Cpu& c) {
    if (g_vtDDVa) return;
    g_vtDDVa   = wx86_scratch_alloc(sizeof g_vtDD);
    g_vtSurfVa = wx86_scratch_alloc(sizeof g_vtSurf);
    g_vtPalVa  = wx86_scratch_alloc(sizeof g_vtPal);
    g_vtClipVa = wx86_scratch_alloc(sizeof g_vtClip);
    if (!g_vtDDVa || !g_vtSurfVa || !g_vtPalVa || !g_vtClipVa) {
        jp("[ddraw] MISC epuise : vtables non posees"); return; }
    c.write(g_vtDDVa,   g_vtDD,   (uint32_t)sizeof g_vtDD);
    c.write(g_vtSurfVa, g_vtSurf, (uint32_t)sizeof g_vtSurf);
    c.write(g_vtPalVa,  g_vtPal,  (uint32_t)sizeof g_vtPal);
    c.write(g_vtClipVa, g_vtClip, (uint32_t)sizeof g_vtClip);
}

uint32_t dd_create(Cpu& c) {
    const uint32_t guid = c.arg(0), pp = c.arg(1), outer = c.arg(2);
    if (!g_armed) {
        jp("[ddraw] DirectDrawCreate(gui=0x%08x, ppDD=0x%08x) -> 0x80004005 (DESARME par D2_DDRAW)",
           guid, pp);
        return kGeneric;
    }
    if (!pp) return kInvalidParam;
    build_vtables(c);
    if (!g_vtDDVa) return kGeneric;
    if (!g_devObj) {
        g_devObj = alloc_obj(g_vtDDVa, MAGIC_DEV, 0);
        if (!g_devObj) return kGeneric;
    }
    c.write_u32(g_devObj + 12, c.read_u32(g_devObj + 12) + 1);
    c.write_u32(pp, g_devObj);
    jp("[ddraw] DirectDrawCreate(gui=0x%08x) -> DD_OK (objet 0x%08x, vtable 0x%08x, %dx%dx%d)",
       guid, g_devObj, g_vtDDVa, g_devW, g_devH, g_devBpp);
    return kOk;
}

uint32_t dd_enum(Cpu& c) {
    // Same honest answer as before (no device), but the line now says so and
    // names the callback the guest wanted invoked.
    jp("[ddraw] DirectDrawEnumerateA(callback=0x%08x, ctx=0x%08x) -> DD_OK, 0 peripherique",
       c.arg(0), c.arg(1));
    return kOk;
}

} // namespace

namespace d2rt { namespace ddraw {

bool enabled() { return g_armed; }

void install(Bridge& br, Cpu& cpu, const HostOps& ops) {
    if (g_built) return;
    g_built = true;
    g_cpu = &cpu;
    g_br = &br;
    g_ops = ops;
    // Armed by default: a guest whose only renderer is DirectDraw cannot run
    // without it. D2_DDRAW=0 restores the pre-shim answer for an A/B.
    const char* k = std::getenv("WX86_DDRAW");
    if (!k) k = std::getenv("D2_DDRAW");
    g_armed = !(k && *k && std::strcmp(k, "0") == 0);

    int slot = 0;
    auto R = [&](uint32_t* vt, const char* name, uint32_t nparams,
                 uint32_t (*fn)(Cpu&)) -> void {
        Shim s;
        s.argc = 1 + nparams;               // COM: `this` is the first stack argument
        s.stdcall_cleanup = true;
        s.tag = std::string("DDRAWVT.dll!") + name;
        s.fn = fn;
        br.register_shim("DDRAWVT.dll", name, s);
        vt[slot++] = br.shim_trap("DDRAWVT.dll", name);
    };

    // Slot order is ddraw.h's, not ours: a guest calls by index. Offsets from
    // IDirectDraw (DX3): 0x00 QI, 0x04 AddRef, 0x08 Release, 0x0c Compact,
    // 0x10 CreateClipper, 0x14 CreatePalette, 0x18 CreateSurface, ...
    slot = 0;
    R(g_vtDD, "IDD_QueryInterface",     2, m_qi);
    R(g_vtDD, "IDD_AddRef",             0, m_addref);
    R(g_vtDD, "IDD_Release",            0, m_dd_release);
    R(g_vtDD, "IDD_Compact",            0, m_dd_compact);
    R(g_vtDD, "IDD_CreateClipper",      3, m_dd_createclipper);
    R(g_vtDD, "IDD_CreatePalette",      4, m_dd_createpalette);
    R(g_vtDD, "IDD_CreateSurface",      3, m_dd_createsurface);
    R(g_vtDD, "IDD_DuplicateSurface",   2, m_dd_duplicate);
    R(g_vtDD, "IDD_EnumDisplayModes",   4, m_dd_enummodes);
    R(g_vtDD, "IDD_EnumSurfaces",       4, m_dd_enumsurfaces);
    R(g_vtDD, "IDD_FlipToGDISurface",   0, m_dd_flipgdi);
    R(g_vtDD, "IDD_GetCaps",            2, m_dd_getcaps);   // 3 pushes at 0x43cd55
    R(g_vtDD, "IDD_GetDisplayMode",     1, m_dd_getdisplaymode);
    R(g_vtDD, "IDD_GetFourCCCodes",     2, m_dd_getfourcc);
    R(g_vtDD, "IDD_GetGDISurface",      1, m_dd_getgdisurface);
    R(g_vtDD, "IDD_GetMonitorFrequency",1, m_dd_getmonitorfreq);
    R(g_vtDD, "IDD_GetScanLine",        1, m_dd_getscanline);
    R(g_vtDD, "IDD_GetVerticalBlankStatus", 1, m_dd_getvblank);
    R(g_vtDD, "IDD_Initialize",         1, m_dd_initialize);
    R(g_vtDD, "IDD_RestoreDisplayMode", 0, m_dd_restoremode);
    R(g_vtDD, "IDD_SetCooperativeLevel",2, m_dd_setcoop);
    R(g_vtDD, "IDD_SetDisplayMode",     3, m_dd_setdisplaymode);
    R(g_vtDD, "IDD_WaitForVerticalBlank",2, m_dd_waitvblank);
    R(g_vtDD, "IDD_GetAvailableVidMem", 3, m_dd_getvidmem);

    // IDirectDrawSurface: 36 slots, 0x00..0x8c in the same header.
    slot = 0;
    R(g_vtSurf, "IDS_QueryInterface",      2, m_qi);
    R(g_vtSurf, "IDS_AddRef",              0, m_addref);
    R(g_vtSurf, "IDS_Release",             0, m_surf_release);
    R(g_vtSurf, "IDS_AddAttachedSurface",  1, m_sf_addattached);
    R(g_vtSurf, "IDS_AddOverlayDirtyRect", 1, m_sf_enumoverlay);
    R(g_vtSurf, "IDS_Blt",                 5, m_sf_blt);
    R(g_vtSurf, "IDS_BltBatch",            3, m_sf_bltbatch);
    R(g_vtSurf, "IDS_BltFast",             5, m_sf_bltfast);
    R(g_vtSurf, "IDS_DeleteAttachedSurface",2, m_sf_delattached);
    R(g_vtSurf, "IDS_EnumAttachedSurfaces",2, m_sf_enumattached);
    R(g_vtSurf, "IDS_EnumOverlayZOrders",  3, m_sf_enumoverlay);
    R(g_vtSurf, "IDS_Flip",                2, m_sf_flip);
    R(g_vtSurf, "IDS_GetAttachedSurface",  2, m_sf_getattached);
    R(g_vtSurf, "IDS_GetBltStatus",        1, m_sf_getbltstatus);
    R(g_vtSurf, "IDS_GetCaps",             1, m_sf_getcaps);
    R(g_vtSurf, "IDS_GetClipper",          1, m_sf_getclipper);
    R(g_vtSurf, "IDS_GetColorKey",         2, m_sf_getcolorkey);
    R(g_vtSurf, "IDS_GetDC",               1, m_sf_getdc);
    R(g_vtSurf, "IDS_GetFlipStatus",       1, m_sf_getflipstatus);
    R(g_vtSurf, "IDS_GetOverlayPosition",  2, m_sf_getoverlaypos);
    R(g_vtSurf, "IDS_GetPalette",          1, m_sf_getpalette);
    R(g_vtSurf, "IDS_GetPixelFormat",      1, m_sf_getpixelformat);
    R(g_vtSurf, "IDS_GetSurfaceDesc",      1, m_sf_getdesc);
    R(g_vtSurf, "IDS_Initialize",          2, m_sf_initialize);
    R(g_vtSurf, "IDS_IsLost",              0, m_sf_islost);
    R(g_vtSurf, "IDS_Lock",                4, m_sf_lock);
    R(g_vtSurf, "IDS_ReleaseDC",           1, m_sf_releasedc);
    R(g_vtSurf, "IDS_Restore",             0, m_sf_restore);
    R(g_vtSurf, "IDS_SetClipper",          1, m_sf_setclipper);
    R(g_vtSurf, "IDS_SetColorKey",         2, m_sf_setcolorkey);
    R(g_vtSurf, "IDS_SetOverlayPosition",  2, m_sf_setoverlaypos);
    R(g_vtSurf, "IDS_SetPalette",          1, m_sf_setpalette);
    R(g_vtSurf, "IDS_Unlock",              1, m_sf_unlock);
    R(g_vtSurf, "IDS_UpdateOverlay",       5, m_sf_updoverlay);
    R(g_vtSurf, "IDS_UpdateOverlayDisplay",1, m_sf_updoverlaydisp);
    R(g_vtSurf, "IDS_UpdateOverlayZOrder", 2, m_sf_updoverlayz);

    // IDirectDrawPalette: 7 slots.
    slot = 0;
    R(g_vtPal, "IDP_QueryInterface", 2, m_qi);
    R(g_vtPal, "IDP_AddRef",         0, m_addref);
    R(g_vtPal, "IDP_Release",        0, m_pal_release);
    R(g_vtPal, "IDP_GetCaps",        1, m_pal_getcaps);
    R(g_vtPal, "IDP_GetEntries",     4, m_pal_getentries);
    R(g_vtPal, "IDP_Initialize",     3, m_pal_initialize);
    R(g_vtPal, "IDP_SetEntries",     4, m_pal_setentries);

    // IDirectDrawClipper: 9 slots in ddraw.h order — GetClipList 3, GetHWnd 4,
    // Initialize 5, IsClipListChanged 6, SetClipList 7, SetHWnd 8. The guest
    // reaches slot 8 three instructions after slot 4 succeeds, so both must
    // exist for the sequence to get past CreateClipper.
    slot = 0;
    R(g_vtClip, "IDC_QueryInterface",    2, m_qi);
    R(g_vtClip, "IDC_AddRef",            0, m_addref);
    R(g_vtClip, "IDC_Release",           0, m_clip_release);
    R(g_vtClip, "IDC_GetClipList",       3, m_clip_getcliplist);
    R(g_vtClip, "IDC_GetHWnd",           1, m_clip_gethwnd);
    R(g_vtClip, "IDC_Initialize",        2, m_clip_initialize);
    R(g_vtClip, "IDC_IsClipListChanged", 1, m_clip_ischanged);
    R(g_vtClip, "IDC_SetClipList",       2, m_clip_setcliplist);
    R(g_vtClip, "IDC_SetHWnd",           2, m_clip_sethwnd);

    // The only two DDRAW.dll exports the guest imports. This registration
    // replaces win32_shims_misc.cpp's "no DirectDraw" stubs, which stay in
    // place as the answer when this unit is disarmed.
    { Shim s; s.argc = 3; s.stdcall_cleanup = true; s.tag = "DDRAW.dll!DirectDrawCreate";
      s.fn = dd_create; br.register_shim("DDRAW.dll", "DirectDrawCreate", s); }
    { Shim s; s.argc = 2; s.stdcall_cleanup = true; s.tag = "DDRAW.dll!DirectDrawEnumerateA";
      s.fn = dd_enum; br.register_shim("DDRAW.dll", "DirectDrawEnumerateA", s); }

    jp("[ddraw] 76 creneaux de vtable alloues (24+36+7+9) ; DirectDraw %s (D2_DDRAW=%s)%s",
       g_armed ? "ARME" : "DESARME", k ? k : "(defaut)",
       g_ops.present ? "" : " — SANS presentateur : rien ne s'affichera");
    if (!g_ops.va_alloc) jp("[ddraw] REFUS: HostOps::va_alloc absent — aucune surface ne peut etre creee");
}

}} // namespace d2rt::ddraw
