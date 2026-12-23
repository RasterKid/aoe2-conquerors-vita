// src/runtime/win32_shims_user32.cpp — see win32_shims_user32.h. These
// bodies are pure functions of their arguments (RECT geometry, string
// scan/lower) or honest constant no-op stubs — no game-window state, no
// dependency on any consumer-hosted helper. The rest of the same group —
// window-subclassing (SetWindowLongA/GetWindowLongA/CallWindowProcA),
// message routing (PostMessageA/SendMessageA), the diagnostic MessageBoxA,
// and wsprintfA/wvsprintfA (need a consumer-hosted string formatter) —
// stays on the consumer side (win32_shims_user32_d2.cpp).
//
// No consumer-side tracing here either (see win32_shims_advapi32.cpp):
// functional behavior is unchanged, only debug-log coverage of these calls
// lives on the consumer side.
#include "win32_shims_user32.h"
#include "runtime/bridge.h"
#include "runtime/cpu.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <utility>
#include <vector>
using namespace d2rt;

// Engine log service — see the note in win32_shims_misc.cpp (local declaration,
// so this unit needs no platform header and compiles in the engine's own
// standalone harness too; it is a no-op off console).
extern "C" void wx86_vita_progress_c(const char* msg);

namespace {
// ---- LoadStringA: the string table lives in the MAPPED guest image ----------
// PeImage lays every section out flat by RVA, so inside the image VA == base +
// RVA and the whole walk is plain Cpu reads — no section table, no host buffer,
// and it keeps working after PeImage::release_image() frees the host copy.

bool ld_u16(Cpu& c, uint32_t va, uint32_t& v) {
    uint8_t b[2];
    if (!c.read(va, b, 2)) return false;
    v = (uint32_t)b[0] | ((uint32_t)b[1] << 8u);
    return true;
}

bool ld_u32(Cpu& c, uint32_t va, uint32_t& v) {
    uint8_t b[4];
    if (!c.read(va, b, 4)) return false;
    v = (uint32_t)b[0] | ((uint32_t)b[1] << 8u) | ((uint32_t)b[2] << 16u) | ((uint32_t)b[3] << 24u);
    return true;
}

// One IMAGE_RESOURCE_DIRECTORY child lookup, id-keyed entries only (a string
// table is keyed by number; a named entry is skipped rather than mis-parsed).
// `child` is the child's offset RELATIVE to the resource base, subdirectory bit
// cleared.
bool res_child(Cpu& c, uint32_t dirva, uint32_t id, uint32_t& child) {
    uint32_t v = 0;
    if (!ld_u32(c, dirva + 12u, v)) return false;
    const uint32_t named = v & 0xFFFFu, ids = v >> 16;   // two WORDs at +12/+14
    for (uint32_t i = 0; i < named + ids; ++i) {
        uint32_t namef = 0, off = 0;
        if (!ld_u32(c, dirva + 16u + i * 8u, namef)) return false;
        if (!ld_u32(c, dirva + 20u + i * 8u, off))   return false;
        if (namef & 0x80000000u) continue;               // named entry
        if ((namef & 0xFFFFu) == id) { child = off & 0x7FFFFFFFu; return true; }
    }
    return false;
}

// RVA + size of the resource DATA for (type, name, first language).
bool res_data(Cpu& c, uint32_t base, uint32_t type, uint32_t name,
              uint32_t& data_rva, uint32_t& data_size) {
    uint32_t lfanew = 0;
    if (!ld_u32(c, base + 0x3Cu, lfanew) || lfanew < 0x40u || lfanew > 0x10000u) return false;
    const uint32_t pe = base + lfanew;
    uint32_t sig = 0;
    if (!ld_u32(c, pe, sig) || sig != 0x00004550u) return false;        // "PE\0\0"
    uint32_t magic = 0;
    if (!ld_u16(c, pe + 0x18u, magic) || magic != 0x010Bu) return false;  // PE32 only
    // Data directory 2 = resources; in PE32 the optional header is 96 bytes
    // before the directory array, and each entry is {VirtualAddress, Size}.
    uint32_t rva = 0;
    if (!ld_u32(c, pe + 0x18u + 96u + 2u * 8u, rva) || !rva) return false;
    const uint32_t rbase = base + rva;
    uint32_t l1 = 0, l2 = 0;
    if (!res_child(c, rbase, type, l1)) return false;
    if (!res_child(c, rbase + l1, name, l2)) return false;
    // Third level: language. Take the first entry — a table normally has one.
    uint32_t cnt32 = 0;
    if (!ld_u32(c, rbase + l2 + 12u, cnt32)) return false;
    if (!((cnt32 & 0xFFFFu) + (cnt32 >> 16))) return false;
    uint32_t off = 0;
    if (!ld_u32(c, rbase + l2 + 20u, off)) return false;                // first entry's OffsetToData
    const uint32_t de = rbase + (off & 0x7FFFFFFFu);                    // IMAGE_RESOURCE_DATA_ENTRY
    if (!ld_u32(c, de, data_rva) || !ld_u32(c, de + 4u, data_size)) return false;
    return data_rva != 0 && data_size >= 2u;
}

// RT_STRING block (id>>4)+1 holds 16 length-prefixed UTF-16 strings in order;
// the wanted one is entry (id & 15). Bounds are checked against the block's
// own reported size, so a truncated/garbage table ends the walk instead of
// reading past it.
bool res_string(Cpu& c, uint32_t base, uint32_t id, uint32_t data_rva, uint32_t data_size,
                std::vector<uint16_t>& out) {
    const uint32_t va = base + data_rva, want = id & 15u;
    uint32_t off = 0;
    for (uint32_t i = 0; i < 16u; ++i) {
        uint32_t len = 0;
        if (off + 2u > data_size || !ld_u16(c, va + off, len)) return false;
        off += 2u;
        if (off + len * 2u > data_size) return false;
        if (i == want) {
            out.clear(); out.reserve(len);
            for (uint32_t k = 0; k < len; ++k) {
                uint32_t w = 0;
                if (!ld_u16(c, va + off + k * 2u, w)) return false;
                out.push_back((uint16_t)w);
            }
            return true;
        }
        off += len * 2u;
    }
    return false;
}

// Win32 contract: always NUL-terminate, truncate instead of overflowing when
// cchBufferMax is small, return the characters written (0 = no such string).
// The write goes through Cpu::write (bounds-checked on both backends), so an
// unreadable guest buffer fails cleanly instead of faulting in the shim.
uint32_t put_ansi(Cpu& c, const std::vector<uint16_t>& s, uint32_t buf, int32_t cch) {
    if (!buf || cch <= 0) return 0;
    const uint32_t room = (uint32_t)cch - 1u;
    uint32_t n = (uint32_t)s.size() < room ? (uint32_t)s.size() : room;
    char tmp[512];
    if (n > (uint32_t)sizeof tmp - 1u) n = (uint32_t)sizeof tmp - 1u;    // far past any real table entry
    for (uint32_t i = 0; i < n; ++i) { const uint16_t w = s[i]; tmp[i] = (char)(w < 0x80u ? w : '?'); }
    tmp[n] = 0;
    return c.write(buf, tmp, n + 1u) ? n : 0u;
}
} // namespace

void win32_shims_user32_install(Bridge& br){
    auto U=[&](const char* name,uint32_t ac,std::function<uint32_t(Cpu&)> fn){
        Shim s; s.argc=ac; s.stdcall_cleanup=true; s.tag=std::string("USER32.dll!")+name;
        s.fn=std::move(fn);
        br.register_shim("USER32.dll",name,s);
    };
    // LoadStringA(HINSTANCE, UINT uID, LPSTR lpBuffer, int cchBufferMax).
    // Real implementation: the text comes from the EXE's own RT_STRING table,
    // read out of the mapped image (res_data/res_string above). It used to
    // write one NUL and return 0, which erased every message the guest built
    // from its resources — starting with the startup error dialog, whose text
    // was invisible for exactly that reason.
    U("LoadStringA",4,[&br](Cpu&c)->uint32_t{
        const uint32_t hinst=c.arg(0);
        // 2026-12-21 (AoK): the game asks language.dll for ids such as 166000
        // (0x28870) and 167210 (0x28d2a). Windows' LoadString resolves a string
        // by the LOW 16 bits of uID: 0x8870 = "2: Joan of Arc", 0x8d2a = the
        // Wallace briefing. The old lookup used the full 32-bit id as the
        // RT_STRING block ((id >> 4) + 1 = 10376) and answered ABSENT, which
        // left the campaign names and the briefing parchment blank.
        const uint32_t id=c.arg(1)&0xFFFFu, buf=c.arg(2);
        const int32_t cch=(int32_t)c.arg(3);
        if(!id || !buf || cch<=0) return 0u;               // Win32: id 0 is not a string
        // hInstance NAMES THE MODULE THAT OWNS THE STRING, and AoE uses it: it
        // asks language.dll for ids 2001/2003, which a caller-module-only
        // lookup answered ABSENT. The caller's module stays the fallback, for a
        // shim reached through a helper DLL (no hInstance of its own).
        const uint32_t ra=c.read_u32(c.reg(R_ESP));
        uint32_t base=0, rva=ra;
        const std::vector<std::pair<uint32_t,uint32_t>> mods=br.loaded_modules();
        for(size_t i=0;i<mods.size();++i){
            if(ra>=mods[i].first && ra<mods[i].first+mods[i].second){ base=mods[i].first; rva=ra-base; break; } }
        uint32_t tbl=0;
        if(hinst){ for(size_t i=0;i<mods.size();++i) if(mods[i].first==hinst){ tbl=hinst; break; } }
        if(!tbl) tbl = base ? base : (mods.empty()?0u:mods.front().first);
        std::vector<uint16_t> s; uint32_t dr=0, dsz=0;
        bool found = tbl
            && res_data(c, tbl, 6u /*RT_STRING*/, (id >> 4) + 1u, dr, dsz)
            && res_string(c, tbl, id, dr, dsz, s) && !s.empty();
        uint32_t used = tbl;
        // FALLBACK: a miss in the named module is retried in every other
        // loaded module (language.dll, the EXE). The 2026-12-19 log shows
        // languagex.dll answering ABSENT to all of its lookups while
        // language.dll holds the same ids (the font names 110/111), which is
        // how the Help Dialog and the menu rollover texts ended up empty.
        // Searching the other modules costs nothing on a hit and gives the
        // strings a second home.
        if (!found) {
            for (size_t i = 0; i < mods.size(); ++i) {
                if (mods[i].first == tbl) continue;
                std::vector<uint16_t> s2; uint32_t dr2=0, dsz2=0;
                if (res_data(c, mods[i].first, 6u, (id >> 4) + 1u, dr2, dsz2)
                    && res_string(c, mods[i].first, id, dr2, dsz2, s2) && !s2.empty()) {
                    s.swap(s2); used = mods[i].first; found = true; break;
                }
            }
        }
        const uint32_t n = found ? put_ansi(c, s, buf, cch) : 0u;
        // One header dump per module that still misses: lfanew/magic/resource
        // rva and the RT_STRING directory walk, so a failing table can be
        // diagnosed from the log without the DLL at hand.
        if (!found && tbl) {
            static uint32_t dumped[4]; static int ndumped = 0;
            bool seen = false;
            for (int i = 0; i < ndumped; ++i) if (dumped[i] == tbl) seen = true;
            if (!seen && ndumped < 4) {
                dumped[ndumped++] = tbl;
                uint32_t lf=0, sig=0, magic=0, rs=0, l1=0, l2=0;
                if (ld_u32(c, tbl + 0x3Cu, lf) && lf >= 0x40u && lf < 0x100000u) {
                    ld_u32(c, tbl + lf, sig);
                    ld_u16(c, tbl + lf + 0x18u, magic);
                    ld_u32(c, tbl + lf + 0x18u + 96u + 2u * 8u, rs);
                }
                const bool okt = rs && res_child(c, tbl + rs, 6u, l1);
                const bool okb = okt && res_child(c, tbl + rs + l1, (id >> 4) + 1u, l2);
                char dm[200];
                std::snprintf(dm, sizeof dm,
                    "widestring: res diag base=0x%08x lfanew=0x%x sig=0x%08x magic=0x%x rsrc=0x%x type6=%d block%d=%d",
                    tbl, lf, sig, magic, rs, (int)okt, (int)((id >> 4) + 1u), (int)okb);
                wx86_vita_progress_c(dm);
            }
        }
        // Log the first few lookups plus every miss: a boot that shows no
        // string is then explained by one line instead of by silence.
        static int calls=0; ++calls;
        if(!found || calls<=4){
            char t[65]; size_t w=0;
            for(size_t i=0;i<s.size() && w+1<sizeof t;i++){ const uint16_t ch=s[i];
                t[w++]=(char)(ch>=0x20u && ch<0x7Fu ? ch : '.'); }
            t[w]=0;
            char m[256];
            std::snprintf(m,sizeof m,
                "widestring: LoadStringA id=%u cch=%d hinst=0x%08x table=0x%08x%s appelant=+0x%x -> %u car.%s \"%s\"",
                id, (int)cch, hinst, used, (used != tbl) ? " (repli)" : "", rva, n, found?"" : " (ABSENT)", t);
            wx86_vita_progress_c(m);
            static int pl=0; if(pl<8){ ++pl; std::printf("%s\n",m); } }
        return n; });
    // LoadStringW stays a stub: no guest here asks for it yet, and a silent
    // wide buffer is the honest answer until one does.
    U("LoadStringW",4,[](Cpu&c){ uint32_t buf=c.arg(2); if(buf){ uint16_t z=0; c.write(buf,&z,2);} return 0u; });
    U("LoadAcceleratorsA",2,[](Cpu&){ return 0x86000010u; });
    // CharLowerBuffA (stdcall 2 args) — lowercases cchLength chars in place, returns
    // cchLength. Unshimmed = ESP drift by 8 on the game-load path. Real impl.
    U("CharLowerBuffA",2,[](Cpu&c){ uint32_t p=c.arg(0),n=c.arg(1);
        for(uint32_t i=0;i<n;i++){ uint8_t ch=0; c.read(p+i,&ch,1);
            if(ch>='A'&&ch<='Z'){ ch=(uint8_t)(ch+32); c.write(p+i,&ch,1);} }
        return n; });
    // PtInRect(const RECT*, POINT): POINT is passed BY VALUE = 2 dwords.
    U("PtInRect",3,[](Cpu&c)->uint32_t{ uint32_t r=c.arg(0); if(!r) return 0u;
        int32_t l=(int32_t)c.read_u32(r),t=(int32_t)c.read_u32(r+4),
                ri=(int32_t)c.read_u32(r+8),b=(int32_t)c.read_u32(r+12),
                x=(int32_t)c.arg(1),y=(int32_t)c.arg(2);
        return (x>=l&&x<ri&&y>=t&&y<b)?1u:0u; });
    // IntersectRect/UnionRect: real Win32 contract handles a degenerate
    // (empty) input specially — IntersectRect zero-fills the dest and
    // returns FALSE when the boxes don't overlap; UnionRect returns the
    // other rect verbatim when one input is empty rather than min/max-ing
    // degenerate (0,0,0,0) coordinates into the result. A naive min/max
    // without these checks silently corrupts the union when one side is
    // empty, which is why this shape (not the simpler one) is the version
    // kept.
    U("IntersectRect",3,[](Cpu&c)->uint32_t{ uint32_t d=c.arg(0),ra=c.arg(1),rb=c.arg(2); if(!d) return 0u;
        auto R=[&](uint32_t p,int i){ return (int32_t)c.read_u32(p+4u*i); };
        int32_t l=std::max(R(ra,0),R(rb,0)),t=std::max(R(ra,1),R(rb,1));
        int32_t r=std::min(R(ra,2),R(rb,2)),bo=std::min(R(ra,3),R(rb,3));
        if(l>=r||t>=bo){ for(int i=0;i<4;i++) c.write_u32(d+4u*i,0); return 0u; }
        c.write_u32(d,l); c.write_u32(d+4,t); c.write_u32(d+8,r); c.write_u32(d+12,bo); return 1u; });
    U("UnionRect",3,[](Cpu&c)->uint32_t{ uint32_t d=c.arg(0),ra=c.arg(1),rb=c.arg(2); if(!d) return 0u;
        auto R=[&](uint32_t p,int i){ return (int32_t)c.read_u32(p+4u*i); };
        bool ea=R(ra,0)>=R(ra,2)||R(ra,1)>=R(ra,3), eb=R(rb,0)>=R(rb,2)||R(rb,1)>=R(rb,3);
        if(ea&&eb){ for(int i=0;i<4;i++) c.write_u32(d+4u*i,0); return 0u; }
        if(ea||eb){ uint32_t src=ea?rb:ra; for(int i=0;i<4;i++) c.write_u32(d+4u*i,(uint32_t)R(src,i)); return 1u; }
        c.write_u32(d,std::min(R(ra,0),R(rb,0))); c.write_u32(d+4,std::min(R(ra,1),R(rb,1)));
        c.write_u32(d+8,std::max(R(ra,2),R(rb,2))); c.write_u32(d+12,std::max(R(ra,3),R(rb,3))); return 1u; });
    U("OffsetRect",3,[](Cpu&c)->uint32_t{ uint32_t r=c.arg(0); if(!r) return 0u;
        int32_t dx=(int32_t)c.arg(1),dy=(int32_t)c.arg(2);
        c.write_u32(r,(uint32_t)((int32_t)c.read_u32(r)+dx)); c.write_u32(r+4,(uint32_t)((int32_t)c.read_u32(r+4)+dy));
        c.write_u32(r+8,(uint32_t)((int32_t)c.read_u32(r+8)+dx)); c.write_u32(r+12,(uint32_t)((int32_t)c.read_u32(r+12)+dy));
        return 1u; });
    U("CopyRect",2,[](Cpu&c){ uint32_t d=c.arg(0),s=c.arg(1); if(!d||!s) return 0u;
        uint8_t b[16]; c.read(s,b,16); c.write(d,b,16); return 1u; });
    U("SetRect",5,[](Cpu&c){ uint32_t p=c.arg(0); if(!p) return 0u;
        for(int i=0;i<4;i++) c.write_u32(p+4u*i,c.arg(1+i)); return 1u; });
    U("SetRectEmpty",1,[](Cpu&c){ uint32_t p=c.arg(0); if(!p) return 0u;
        for(int i=0;i<4;i++) c.write_u32(p+4u*i,0); return 1u; });
    U("IsRectEmpty",1,[](Cpu&c){ uint32_t p=c.arg(0); if(!p) return 1u;
        int32_t l=(int32_t)c.read_u32(p),t=(int32_t)c.read_u32(p+4),r=(int32_t)c.read_u32(p+8),bo=(int32_t)c.read_u32(p+12);
        return (l>=r||t>=bo)?1u:0u; });
    U("EqualRect",2,[](Cpu&c){ uint32_t a2=c.arg(0),b2=c.arg(1); if(!a2||!b2) return 0u;
        for(int i=0;i<4;i++) if(c.read_u32(a2+4u*i)!=c.read_u32(b2+4u*i)) return 0u; return 1u; });
    U("InflateRect",3,[](Cpu&c){ uint32_t p=c.arg(0); if(!p) return 0u;
        int32_t dx=(int32_t)c.arg(1),dy=(int32_t)c.arg(2);
        c.write_u32(p+0,(uint32_t)((int32_t)c.read_u32(p+0)-dx)); c.write_u32(p+4,(uint32_t)((int32_t)c.read_u32(p+4)-dy));
        c.write_u32(p+8,(uint32_t)((int32_t)c.read_u32(p+8)+dx)); c.write_u32(p+12,(uint32_t)((int32_t)c.read_u32(p+12)+dy));
        return 1u; });
    U("TranslateAcceleratorA",3,[](Cpu&){ return 0u; });
    U("TranslateAccelerator",3,[](Cpu&){ return 0u; });
    U("CharNextA",1,[](Cpu&c){ uint32_t p=c.arg(0); uint8_t b=0; c.read(p,&b,1); return p+(b?1:0); });
    // GetSystemMetrics: real impl (SM_CXSCREEN=0/SM_CYSCREEN=1) lives in
    // win32_shims_window.cpp, which reads the shared wx86_screen_w/h() — a
    // single registration, not duplicated here.
    U("IsWindow",1,[](Cpu&){ return 0u; });
    U("FindWindowA",2,[](Cpu&){ return 0u; });
    U("GetDesktopWindow",0,[](Cpu&){ return 0u; });
    U("DestroyWindow",1,[](Cpu&){ return 1u; });
    // Generic Win32 coverage: no known guest calls this, kept so another
    // Win32 binary already finds it here — standard arity, honest return,
    // same caution as the rest of this file.
    U("EnableWindow",2,[](Cpu&){ return 0u; });                 // previous state: the window was not disabled
    U("MessageBeep",1,[](Cpu&){ return 1u; });                  // no audio device
}
