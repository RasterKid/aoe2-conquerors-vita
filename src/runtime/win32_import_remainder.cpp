// win32_import_remainder.cpp -- see win32_import_remainder.h.
#include "win32_import_remainder.h"
#include "runtime/bridge.h"
#include "runtime/cpu.h"
#include "runtime/rt_host.h"
#include "runtime/guest_thread.h"       // full d2rt::ThreadScheduler (g_sched->request_shutdown())
#include "runtime/win32_shims_gdi32.h"  // wx86_screen_w/wx86_screen_h
#include "runtime/d2ini.h"              // ini_lookup() for GetPrivateProfileStringA/IntA
#include "platform/vita_present.h"      // d2vita_progress
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <vector>
using namespace d2rt;

// DrawTextA/DrawTextExA: see the registration site. Returns the height of one
// 8x16 line, as the old stub always did, so callers keep their layout.
uint32_t wx86_gdi_text_color();

// ONE pass per single-line text.
//
// The guest draws the tooltip FIVE times, one pass per shadow offset (rect
// origins (0,0), (0,2), (2,0), (2,2), (1,1)), and again with the text colour.
// The port has no shadow blending: every shifted copy just thickens the
// glyphs, and the player sees "bold" text (2026-12-15 12:12). The pass at the
// SMALLEST rect origin is the one that must stay, so a shifted copy is
// dropped. A pass more than 2 px away from that origin is a different place
// and starts a new group, so a title drawn twice is never lost.
// D2_TTONE=0 draws every pass again.
static bool ttone_on() {
    static const int v = []{ const char* e = std::getenv("D2_TTONE");
                             return !(e && e[0] == '0' && e[1] == 0); }();
    return v != 0;
}
static bool ttone_skip(uint32_t hdc, const std::string& t, int l, int tp) {
    struct Rec { uint32_t hdc, hash; int l, tp; };
    static Rec rec[8] = {};
    const uint32_t h = (uint32_t)std::hash<std::string>{}(t);
    int slot = -1;
    for (int i = 0; i < 8; ++i) {
        if (!rec[i].hash) { if (slot < 0) slot = i; continue; }
        if (rec[i].hdc != hdc || rec[i].hash != h) continue;
        const int dl = l - rec[i].l, dt = tp - rec[i].tp;
        if (dl > 2 || dl < -2 || dt > 2 || dt < -2) {      // another place
            rec[i].l = l; rec[i].tp = tp; return false; }
        if (l < rec[i].l || tp < rec[i].tp) { rec[i].l = l; rec[i].tp = tp; return false; }
        return (l != rec[i].l || tp != rec[i].tp);         // a shifted copy
    }
    if (slot < 0) slot = 0;
    rec[slot].hdc = hdc; rec[slot].hash = h ? h : 1u; rec[slot].l = l; rec[slot].tp = tp;
    return false;
}

// Line width in pixels, from the same glyph table the port draws with
// (d2vita_char_w, weak: 0 when the proportional table is off -> 8 px cell).
extern "C" uint32_t d2vita_char_w(unsigned ch) __attribute__((weak));
static int dtw_cw(unsigned char ch){
    if (d2vita_char_w) { const uint32_t w = d2vita_char_w(ch); if (w) return (int)w; }
    return 8; }
static int dtw_strw(const std::string& s){
    int w = 0; for (size_t i = 0; i < s.size(); ++i) w += dtw_cw((unsigned char)s[i]); return w; }
// Split on explicit newlines only (DT_SINGLELINE, or no DT_WORDBREAK).
static std::vector<std::string> dtw_lines_plain(const std::string& t){
    std::vector<std::string> out; std::string cur;
    for (size_t i = 0; i < t.size(); ++i) {
        if (t[i] == '\r') continue;
        if (t[i] == '\n') { out.push_back(cur); cur.clear(); continue; }
        cur.push_back(t[i]); }
    out.push_back(cur); return out; }
// DT_WORDBREAK: greedy word wrap to maxw px (a word longer than maxw is cut
// at the edge). The old shim drew ONE line and let the rest fall outside the
// rect: the tutorial message bar (rect 619x48, flags 0x10) lost its tail, and
// any long briefing text drew past the parchment.
static std::vector<std::string> dtw_wrap(const std::string& t, int maxw){
    std::vector<std::string> out; std::string cur;
    if (maxw < 1) maxw = 1;
    size_t i = 0;
    while (i < t.size()) {
        const char ch = t[i];
        if (ch == '\r') { ++i; continue; }
        if (ch == '\n') { out.push_back(cur); cur.clear(); ++i; continue; }
        if (ch == ' ') {
            if (!cur.empty()) cur.push_back(' ');
            ++i; continue; }
        size_t j = i; while (j < t.size() && t[j] != ' ' && t[j] != '\n' && t[j] != '\r') ++j;
        std::string word = t.substr(i, j - i); i = j;
        std::string cand = cur.empty() ? word : (cur + word);
        if (dtw_strw(cand) <= maxw) { cur = cand; continue; }
        if (!cur.empty()) { out.push_back(cur); cur.clear(); }
        if (dtw_strw(word) <= maxw) { cur = word; continue; }
        // hard-break a word that is wider than the rect
        std::string part;
        for (size_t k = 0; k < word.size(); ++k) {
            const unsigned char wc = (unsigned char)word[k];
            if (!part.empty() && dtw_strw(part) + dtw_cw(wc) > maxw) {
                out.push_back(part); part.clear(); }
            part.push_back((char)wc); }
        cur = part; }
    out.push_back(cur); return out; }
static uint32_t drawtext_a(Cpu& c){
    static const int on = []{ const char* e=std::getenv("D2_GDIDRAWTEXT");
                              return !(e && e[0]=='0' && e[1]==0); }();
    const uint32_t hdc = c.arg(0), sp = c.arg(1);
    const int32_t len = (int32_t)c.arg(2);
    const uint32_t r = c.arg(3), flags = c.arg(4);
    const std::string t = gread_mb(c, sp, len < 0 ? -1 : len);
    // DT_WORDBREAK (0x10) without DT_SINGLELINE (0x20) wraps inside the rect.
    const bool wrap = (flags & 0x10u) != 0 && (flags & 0x20u) == 0;
    const int rl0 = r ? (int)c.read_u32(r) : 0, rt0 = r ? (int)c.read_u32(r+4) : 0;
    const int rr0 = r ? (int)c.read_u32(r+8) : 0;
    const int maxw0 = (rr0 > rl0) ? (rr0 - rl0) : 0;
    if (r && (flags & 0x400u)) {                              // DT_CALCRECT
        const std::vector<std::string> ls = wrap ? dtw_wrap(t, maxw0)
                                                 : dtw_lines_plain(t);
        int mw = 0; for (size_t i = 0; i < ls.size(); ++i) { const int w = dtw_strw(ls[i]); if (w > mw) mw = w; }
        if (!wrap) mw = (int)t.size() * 8;                    // old single-line answer
        const uint32_t h = (uint32_t)((ls.empty() ? 1 : ls.size()) * 16);
        c.write_u32(r+8, (uint32_t)rl0 + (uint32_t)mw);
        c.write_u32(r+12, (uint32_t)rt0 + h);
        return h; }
    if (on && r && !t.empty()) {
        const int l=(int)c.read_u32(r), tp=(int)c.read_u32(r+4);
        const int rr=(int)c.read_u32(r+8), bb=(int)c.read_u32(r+12);
        const int wpx=(int)t.size()*8;
        // The shadow copies are dropped before any pixel is written.
        if (ttone_on() && (flags & 0x20u) && (bb - tp) <= 40 && ttone_skip(hdc, t, l, tp)) {
            static int said = 0;
            if (said < 3) { ++said; char m[128];
                std::snprintf(m, sizeof m,
                    "texteD: copie d'ombre %d,%d sautee (D2_TTONE=0 pour la voir)", l, tp);
                d2vita_progress(m); }
            return 16u; }
        const std::vector<std::string> ls = wrap ? dtw_wrap(t, rr > l ? rr - l : 0)
                                                 : dtw_lines_plain(t);
        const int nlines = ls.empty() ? 1 : (int)ls.size();
        const int totalH = nlines * 16;
        int y = tp;
        // Vertical placement: DT_SINGLELINE with no vertical flag means TOP,
        // and the 2026-12-15 10:31 run shows why that mattered -- the help line
        // arrives as flags=0x28 (DT_SINGLELINE|DT_BOTTOM) in a rect 31 px tall,
        // and the guest then copies the BOTTOM 18 rows of that surface (rows
        // 16..34) to the screen: text drawn at the top row was cut away whole.
        if (flags & 0x4)      y = tp + ((bb-tp) - totalH)/2;  // DT_VCENTER
        else if (flags & 0x8) y = bb - totalH;                // DT_BOTTOM
        // The colour THAT DC last selected: Windows keeps SetTextColor per
        // device context. The 2026-12-15 11:10 run shows why -- the tooltip
        // arrived MAGENTA on the tooltip bar's own DC (white is what the panel
        // uses), because the one global colour had been set by another drawer.
        const uint32_t col = wx86_gdi_text_color_dc(hdc);
        int ink = 0, x0 = l, y0 = y, wmax = 0;
        for (int li = 0; li < nlines; ++li) {
            const std::string& s = ls.empty() ? t : ls[(size_t)li];
            // Single line keeps the old cell-width geometry; wrapped lines are
            // centred / right-aligned on their measured width.
            const int lw = wrap ? dtw_strw(s) : (int)s.size()*8;
            int x = l;
            if (flags & 0x1)      x = l + ((rr-l) - lw)/2;    // DT_CENTER
            else if (flags & 0x2) x = rr - lw;                // DT_RIGHT
            if (li == 0) { x0 = x; y0 = y; }
            if (lw > wmax) wmax = lw;
            ink += d2_gdi_text_out(hdc, x, y, s.c_str(), (int)s.size(), col);
            y += 16; }
        // One line per DISTINCT draw, 60 at most: a tooltip redraws every frame
        // and would spend any flat budget at once.
        static int n=0, lx=-1, ly=-1, lw=-1; static char last[48]={0};
        char b[48]; size_t k=0;
        for (size_t i=0;i<t.size() && k+1<sizeof b;++i){ const unsigned char ch=(unsigned char)t[i];
            b[k++]=(ch>=32u&&ch<127u)?(char)ch:'.'; }
        b[k]=0;
        if (n<60 && (x0!=lx || y0!=ly || wmax!=lw || std::strcmp(b,last)!=0)) {
            ++n; lx=x0; ly=y0; lw=wmax; std::snprintf(last,sizeof last,"%s",b);
            char m[192];
            std::snprintf(m,sizeof m,"texteD: hdc=0x%08x x=%d y=%d rect=(%d,%d,%d,%d) flags=0x%x px=%d couleur=%06x '%s'",
                          hdc, x0, y0, l, tp, rr, bb, flags, ink, col & 0xFFFFFFu, b);
            d2vita_progress(m); }
        return (uint32_t)totalH; }
    return 16u; }

void win32_import_remainder_install(Bridge& br){
    bool trace = getenv("TRACE")!=nullptr;
    auto K=[&](const char* name,uint32_t ac,std::function<uint32_t(Cpu&)> fn){
        std::string tag=std::string("KERNEL32.dll!")+name;
        Shim s; s.argc=ac; s.stdcall_cleanup=true; s.tag=tag;
        if(trace||getenv("TRACEAFTER"))   // wrapper only when tracing can ever fire — else register the bare fn (one less std::function hop per call)
            s.fn=[fn,tag,trace](Cpu&c)->uint32_t{ uint32_t r=fn(c); if(trace||g_traceOn) std::printf("    %3d %-40s -> 0x%08x\n",++g_calls,tag.c_str(),r); return r; };
        else s.fn=std::move(fn);
        br.register_shim("KERNEL32.dll",name,s);
    };
    auto U=[&](const char* name,uint32_t ac,std::function<uint32_t(Cpu&)> fn){
        std::string tag=std::string("USER32.dll!")+name;
        Shim s; s.argc=ac; s.stdcall_cleanup=true; s.tag=tag;
        if(trace||getenv("TRACEAFTER"))
            s.fn=[fn,tag,trace](Cpu&c){ uint32_t r=fn(c); if(trace||g_traceOn) std::printf("    %3d %-40s -> 0x%08x\n",++g_calls,tag.c_str(),r); return r; };
        else s.fn=std::move(fn);
        br.register_shim("USER32.dll",name,s);
    };
    auto REG=[&](const char* dll,const char* name,uint32_t ac,std::function<uint32_t(Cpu&)> fn){
        Shim s; s.argc=ac; s.stdcall_cleanup=true; s.tag=std::string(dll)+"!"+name; s.fn=std::move(fn);
        br.register_shim(dll,name,s); };

    // ---------------- KERNEL32: the remainder ----------------
    // The fourteen string, console, and date/time formatting shims that used
    // to live here moved to the engine's locale support.
    K("FatalAppExitA",2,[&br](Cpu&c){ char m[160]; std::string t=gread_mb(c,c.arg(1),-1);
        std::snprintf(m,sizeof m,"FatalAppExitA: %s",t.c_str()); d2vita_progress(m);
        g_stop=true; g_stopReason="FatalAppExitA"; if(g_sched) g_sched->request_shutdown();
        br.redirect_next(br.sentinel()); return 0u; });
    // RaiseException: exception 0x406D1388 (MSVC thread-name exception) is
    // raised then ALWAYS continued — swallowing it matches real Windows
    // behavior. Anything else = a real guest error -> named halt (no
    // corrupted frame).
    K("RaiseException",4,[&br](Cpu&c){ uint32_t code=c.arg(0);
        if(code==0x406D1388u) return 0u;
        char m[96]; std::snprintf(m,sizeof m,"RaiseException 0x%08x -> arret controle",code); d2vita_progress(m);
        g_stop=true; g_stopReason=m; if(g_sched) g_sched->request_shutdown();
        br.redirect_next(br.sentinel()); return 0u; });
    K("FindResourceA",3,[](Cpu&c){ set_lasterr(c,1814); return 0u; });            // RESOURCE_NAME_NOT_FOUND
    K("LoadResource",2,[](Cpu&){ return 0u; });
    K("LockResource",1,[](Cpu&){ return 0u; });
    K("SizeofResource",2,[](Cpu&){ return 0u; });
    K("FreeResource",1,[](Cpu&){ return 1u; });
    K("GlobalLock",1,[](Cpu&c){ return c.arg(0); });                              // GlobalAlloc returns the address
    K("GlobalUnlock",1,[](Cpu&){ return 1u; });
    K("GetFileTime",4,[](Cpu&c){ uint8_t z[8]={0};
        for(int i=1;i<4;i++) if(c.arg(i)) c.write(c.arg(i),z,8); return 1u; });
    K("GetTempFileNameA",4,[](Cpu&c){ static uint32_t uq=0x100;
        std::string path=gread_mb(c,c.arg(0),-1), pre=gread_mb(c,c.arg(1),-1);
        uint32_t u=c.arg(2)?c.arg(2):++uq; char t[300];
        std::snprintf(t,sizeof t,"%s\\%.3s%04X.TMP",path.c_str(),pre.c_str(),u&0xFFFF);
        if(c.arg(3)) c.write(c.arg(3),t,(uint32_t)std::strlen(t)+1); return u; });
    K("GetExitCodeProcess",2,[](Cpu&c){ if(c.arg(1)) c.write_u32(c.arg(1),0); return 1u; });
    K("GetProcessId",1,[](Cpu&){ return 1u; });
    K("ReadProcessMemory",5,[](Cpu&c){ uint32_t h=c.arg(0),src=c.arg(1),dst=c.arg(2),n=c.arg(3);
        if(h!=0xFFFFFFFFu){ set_lasterr(c,5); return 0u; }        // only the current process
        std::vector<uint8_t> b(n); c.read(src,b.data(),n); c.write(dst,b.data(),n);
        if(c.arg(4)) c.write_u32(c.arg(4),n); return 1u; });      // honest self-introspection
    K("CreateProcessA",10,[](Cpu&c){ set_lasterr(c,2); return 0u; });             // external launch: clean failure
    K("IsBadStringPtrA",2,[](Cpu&c){ return c.arg(0)?0u:1u; });
    // On exit, dump the guest CALLER CHAIN (return addresses on the stack in
    // the Game.exe .text range) into the progress file: on Vita3K the game
    // quits cleanly after name-entry WM_CHARs and stdout is lost — this is
    // the only way to see WHO decided to exit.
    static auto exit_chain=[](Cpu&c,const char* tag,uint32_t code){
        char m[200]; int p=std::snprintf(m,sizeof m,"%s code=%u chain:",tag,code);
        uint32_t lo=g_d2base+0x1000, hi=g_d2base+0x2cb5a1, esp=c.reg(R_ESP);
        for(int i=0,shown=0; i<512 && shown<10; i++){
            uint32_t v=c.read_u32(esp+i*4);
            if(v>=lo && v<hi){ p+=std::snprintf(m+p,(size_t)(sizeof m-p)," %08x",v); shown++; } }
        std::printf("[%s]\n",m); d2vita_progress(m); d2_crashlog("%s",m); std::fflush(stdout); };
    // ^ ALSO in crash.log: boot_progress.txt is rotated at every boot and is
    // the one file a console report may pull incompletely, while this chain
    // (guest return addresses inside the module) is the single line that says
    // WHO ended the run -- the question an early "shutdown requested" raises.
    // ExitProcess: Win32 terminates the WHOLE process and NEVER returns. The old
    // shim RETURNED to the guest, so the caller's `call ExitProcess; int3` guard
    // tripped the int3. Redirect the next guest fetch to the sentinel so NO guest
    // instruction after the CALL executes, then shut the scheduler down (all threads).
    K("ExitProcess",1,[&br](Cpu&c)->uint32_t{ exit_chain(c,"ExitProcess",c.arg(0));
        br.redirect_next(br.sentinel());
        g_stop=true; g_stopReason="ExitProcess"; if(g_sched) g_sched->request_shutdown();
        return c.arg(0); });
    K("TerminateProcess",2,[&br](Cpu&c)->uint32_t{ exit_chain(c,"TerminateProcess",c.arg(1));
        br.redirect_next(br.sentinel());
        g_stop=true; g_stopReason="TerminateProcess"; if(g_sched) g_sched->request_shutdown();
        return 1u; });
    K("FormatMessageA",7,[](Cpu&c){ uint32_t flags=c.arg(0),buf=c.arg(4); const char* m="Error"; int n=(int)std::strlen(m)+1;
        if(flags&0x100u){ uint32_t p=halloc(n); c.write(p,m,n); c.write_u32(buf,p);} else c.write(buf,m,n); return (uint32_t)(n-1); });
    // .ini readers — wired to a REAL file (see ini_get/ini_lookup). A missing
    // file or key => UNCHANGED Win32 semantics: the caller's default (IntA) /
    // lpDefault copied into the buffer (StringA). So the old behavior stays
    // the default, and D2's 58 flags become tunable by dropping a D2.ini into
    // the data or write directory.
    K("GetPrivateProfileStringA",6,[](Cpu&c){ uint32_t def=c.arg(2),out=c.arg(3),sz=c.arg(4);
        std::string s=def?gread_mb(c,def,-1):"";
        { std::string sect=c.arg(0)?gread_mb(c,c.arg(0),-1):"", key=c.arg(1)?gread_mb(c,c.arg(1),-1):"",
                      file=c.arg(5)?gread_mb(c,c.arg(5),-1):"", v;
          if(!file.empty() && !sect.empty() && !key.empty() && ini_lookup(file,sect,key,v)){
              s=v;
              if(env_filelog()) std::fprintf(stderr,"    [ini] [%s] %s = \"%s\"\n",sect.c_str(),key.c_str(),v.c_str()); } }
        if(sz&&s.size()>=sz) s.resize(sz-1);
        if(out) c.write(out,s.c_str(),(uint32_t)s.size()+1); return (uint32_t)s.size(); });
    K("GetPrivateProfileIntA",4,[](Cpu&c){
        std::string sect=c.arg(0)?gread_mb(c,c.arg(0),-1):"", key=c.arg(1)?gread_mb(c,c.arg(1),-1):"",
                    file=c.arg(3)?gread_mb(c,c.arg(3),-1):"", v;
        if(!file.empty() && !sect.empty() && !key.empty() && ini_lookup(file,sect,key,v)){
            uint32_t r=(uint32_t)strtoul(v.c_str(),nullptr,0);
            if(env_filelog()) std::fprintf(stderr,"    [ini] [%s] %s = %u\n",sect.c_str(),key.c_str(),r);
            return r; }
        return c.arg(2); });                                       // -> nDefault

    // ---------------- USER32: real clipboard + remainder ----------------
    static uint32_t s_clipFmt=0, s_clipPtr=0;
    U("OpenClipboard",1,[](Cpu&){ return 1u; });
    U("CloseClipboard",0,[](Cpu&){ return 1u; });
    U("EmptyClipboard",0,[](Cpu&){ s_clipFmt=0; s_clipPtr=0; return 1u; });
    U("SetClipboardData",2,[](Cpu&c){ s_clipFmt=c.arg(0); s_clipPtr=c.arg(1); return s_clipPtr; });
    U("GetClipboardData",1,[](Cpu&c){ return c.arg(0)==s_clipFmt?s_clipPtr:0u; });
    U("IsClipboardFormatAvailable",1,[](Cpu&c){ return (s_clipPtr&&c.arg(0)==s_clipFmt)?1u:0u; });
    U("GetKeyboardLayout",1,[](Cpu&){ uint32_t l=detect_lcid(); return (l<<16)|l; });
    U("IsIconic",1,[](Cpu&){ return 0u; });
    U("IsWindowVisible",1,[](Cpu&){ return 1u; });
    U("GetSysColor",1,[](Cpu& c){ switch(c.arg(0)){ case 5u: return 0x00ffffffu; case 8u: return 0x00000000u; case 15u: return 0x00c0c0c0u; default: return 0x00808080u; } });
    U("MoveWindow",6,[](Cpu&){ return 1u; });
    U("GetWindowPlacement",2,[](Cpu&c){ uint32_t p=c.arg(1); if(!p) return 0u;
        c.write_u32(p,44); c.write_u32(p+4,0); c.write_u32(p+8,1);               // length,flags,SW_SHOWNORMAL
        for(int i=3;i<7;i++) c.write_u32(p+4u*i,0);
        c.write_u32(p+28,0); c.write_u32(p+32,0); c.write_u32(p+36,wx86_screen_w()); c.write_u32(p+40,wx86_screen_h()); return 1u; });
    U("MonitorFromWindow",2,[](Cpu&){ return 0x87000009u; });
    U("GetMonitorInfoA",2,[](Cpu&c){ uint32_t p=c.arg(1); if(!p) return 0u;
        c.write_u32(p+4,0); c.write_u32(p+8,0); c.write_u32(p+12,wx86_screen_w()); c.write_u32(p+16,wx86_screen_h());   // rcMonitor
        c.write_u32(p+20,0); c.write_u32(p+24,0); c.write_u32(p+28,wx86_screen_w()); c.write_u32(p+32,wx86_screen_h()); // rcWork
        c.write_u32(p+36,1); return 1u; });                                       // MONITORINFOF_PRIMARY
    // DrawTextA / DrawTextExA: the run used to answer DT_CALCRECT and DROP
    // every real draw (return 16, paint nothing).
    //
    // EMPIRES imports DrawTextA 22 times (Ghidra recon, build-vita/recon_crash.txt)
    // and the 2026-12-15 09:47 log shows the cost: the panel labels arrive as
    // TextOutA (130 distinct runs logged, all visible on screen) and NOT ONE
    // line of text reaches the log for the in-game tooltip, which the player
    // does not see (shot_1.bmp against the PC reference). A drawer answered by
    // a number is a drawer whose text never exists.
    //
    // Drawn now with the port's 8x16 font, ONE line, honouring DT_CENTER,
    // DT_RIGHT and DT_VCENTER. DT_WORDBREAK is not implemented yet: a long
    // string stays on one line, which is what the tooltip needs.
    // D2_GDIDRAWTEXT=0 restores the old silence.
    U("DrawTextA",5,[](Cpu&c){ return drawtext_a(c); });
    U("DrawTextExA",6,[](Cpu&c){ return drawtext_a(c); });   // same first five args
    // wsprintfA/wvsprintfA: CDECL varargs (caller cleans up) -> manual Shim,
    // argc=0/cleanup=false. Mini-formatter %[-0width][l]{d,i,u,x,X,s,c,%}.
    { auto fmtA=[](Cpu& c,uint32_t fmtp,std::function<uint32_t()> next)->std::string{
          std::string f=gread_mb(c,fmtp,-1), out;
          for(size_t i=0;i<f.size()&&out.size()<1024;i++){
              char ch=f[i];
              if(ch!='%'){ out+=ch; continue; }
              std::string spec="%"; ++i;
              while(i<f.size()&&(f[i]=='-'||f[i]=='0'||f[i]=='#'||f[i]==' '||(f[i]>='1'&&f[i]<='9')||f[i]=='.')) spec+=f[i++];
              if(i<f.size()&&f[i]=='l') spec+=f[i++];
              if(i>=f.size()) break;
              char cv=f[i]; char tmp[64];
              if(cv=='%'){ out+='%'; continue; }
              if(cv=='s'){ uint32_t p=next(); out+= p?gread_mb(c,p,-1):std::string("(null)"); continue; }
              if(cv=='c'){ out+=(char)next(); continue; }
              if(cv=='d'||cv=='i'){ spec+="d"; std::snprintf(tmp,sizeof tmp,spec.c_str(),(int32_t)next()); out+=tmp; continue; }
              if(cv=='u'){ spec+="u"; std::snprintf(tmp,sizeof tmp,spec.c_str(),next()); out+=tmp; continue; }
              if(cv=='x'||cv=='X'){ spec+=cv; std::snprintf(tmp,sizeof tmp,spec.c_str(),next()); out+=tmp; continue; }
              out+=cv;                                            // unknown: literal
          }
          return out; };
      // FAST formatter, same walk and same 1024 cap as fmtA above, without
      // std::function, without a std::string per specifier, and with the
      // plain %d/%u/%x (no flag, no width) converted directly instead of
      // through newlib's snprintf. The game calls wsprintfA 30-60 times per
      // frame (UI text): ~14 us per call measured on console (block
      // sampler, Act V patrol, 28/09/2026), 1.45 % of the frame.
      // fmtA stays as the ORACLE: D2_WSPRINTF_VERIFY=1 runs both on every
      // call and counts any difference in the text or the length.
      auto fmtFast=[](Cpu& c,uint32_t fmtp,auto next,std::string& out){
          const std::string f=gread_mb(c,fmtp,-1);
          out.clear(); out.reserve(f.size()+64);
          const size_t n=f.size();
          for(size_t i=0;i<n&&out.size()<1024;i++){
              const char ch=f[i];
              if(ch!='%'){ out+=ch; continue; }
              char spec[40]; size_t sl=0; spec[sl++]='%'; ++i;
              bool plain=true;
              while(i<n&&(f[i]=='-'||f[i]=='0'||f[i]=='#'||f[i]==' '||(f[i]>='1'&&f[i]<='9')||f[i]=='.')){
                  if(sl<sizeof spec-4) spec[sl++]=f[i]; plain=false; ++i; }
              if(i<n&&f[i]=='l'){ if(sl<sizeof spec-4) spec[sl++]='l'; ++i; }
              if(i>=n) break;
              const char cv=f[i]; char tmp[64];
              if(cv=='%'){ out+='%'; continue; }
              if(cv=='s'){ const uint32_t p=next(); if(p) out+=gread_mb(c,p,-1); else out+="(null)"; continue; }
              if(cv=='c'){ out+=(char)next(); continue; }
              if(cv=='d'||cv=='i'||cv=='u'||cv=='x'||cv=='X'){
                  const uint32_t v=next();
                  if(plain){
                      char* e=tmp+sizeof tmp; char* q=e;
                      if(cv=='x'||cv=='X'){ const char* dg=(cv=='x')?"0123456789abcdef":"0123456789ABCDEF";
                          uint32_t u=v; do{ *--q=dg[u&15u]; u>>=4; }while(u); }
                      else if(cv=='u'){ uint32_t u=v; do{ *--q=(char)('0'+u%10u); u/=10u; }while(u); }
                      else { const int32_t sv=(int32_t)v; uint32_t u=sv<0?0u-(uint32_t)sv:(uint32_t)sv;
                             do{ *--q=(char)('0'+u%10u); u/=10u; }while(u); if(sv<0) *--q='-'; }
                      out.append(q,(size_t)(e-q)); continue; }
                  spec[sl++]=(cv=='i')?'d':cv; spec[sl]=0;
                  if(cv=='d'||cv=='i') std::snprintf(tmp,sizeof tmp,spec,(int32_t)v);
                  else std::snprintf(tmp,sizeof tmp,spec,v);
                  out+=tmp; continue; }
              out+=cv;                                            // unknown: literal
          }
      };
      static const bool vfy = std::getenv("D2_WSPRINTF_VERIFY") != nullptr;
      static uint64_t vfyN=0, vfyBad=0;
      // c.write, not a hostptr memcpy: it keeps the dynarec's dirty-page
      // tracking, exactly as before.
      auto emit=[](Cpu& c,uint32_t buf,const std::string& r){
          if(buf) c.write(buf,r.c_str(),(uint32_t)r.size()+1); };
      auto run=[fmtA,fmtFast,emit](Cpu& c,uint32_t buf,uint32_t fp,uint32_t args)->uint32_t{
          static std::string r;
          uint32_t a=args;
          fmtFast(c,fp,[&](){ const uint32_t v=c.read_u32(a); a+=4; return v; },r);
          if(vfy){
              uint32_t b=args;
              const std::string ref=fmtA(c,fp,[&](){ const uint32_t v=c.read_u32(b); b+=4; return v; });
              ++vfyN;
              if(ref!=r){ ++vfyBad;
                  if(vfyBad<=8) jpline("wsprintf ORACLE: divergence #%llu fmt=\"%.60s\" attendu=\"%.60s\" obtenu=\"%.60s\"",
                      (unsigned long long)vfyBad,gread_mb(c,fp,-1).c_str(),ref.c_str(),r.c_str()); }
              if((vfyN&4095u)==0) jpline("wsprintf ORACLE: %llu appels compares, %llu divergences",(unsigned long long)vfyN,(unsigned long long)vfyBad);
          }
          emit(c,buf,r);
          return (uint32_t)r.size(); };
      Shim ws; ws.argc=0; ws.stdcall_cleanup=false; ws.tag="USER32.dll!wsprintfA";
      ws.fn=[run](Cpu&c)->uint32_t{ const uint32_t E=c.reg(R_ESP);
          return run(c,c.read_u32(E+4),c.read_u32(E+8),E+12); };
      br.register_shim("USER32.dll","wsprintfA",ws);
      Shim wv=ws; wv.tag="USER32.dll!wvsprintfA";
      wv.fn=[run](Cpu&c)->uint32_t{ const uint32_t E=c.reg(R_ESP);
          return run(c,c.read_u32(E+4),c.read_u32(E+8),c.read_u32(E+12)); };
      br.register_shim("USER32.dll","wvsprintfA",wv); }

    // ---------------- ADVAPI32: NT services (never actually a service) -----
    // (A() used to live here before ADVAPI32 was extracted — REG() is the
    // same registration mechanism, already in scope at this point.)
    REG("ADVAPI32.dll","RegisterServiceCtrlHandlerA",2,[](Cpu&c){ set_lasterr(c,1063); return 0u; });
    REG("ADVAPI32.dll","SetServiceStatus",2,[](Cpu&){ return 0u; });
    REG("ADVAPI32.dll","StartServiceCtrlDispatcherA",1,[](Cpu&c){ set_lasterr(c,1063); return 0u; }); // FAILED_SERVICE_CONTROLLER_CONNECT

    // ---------------- ole32 / VERSION / PSAPI ------------------------------
    REG("ole32.dll","CoTaskMemFree",1,[](Cpu&){ return 0u; });
    // VerQueryValueA (VERSION.dll) and GetModuleInformation (PSAPI.DLL) ->
    // see win32_shims_version_install()/win32_shims_psapi_install() above.
    REG("PSAPI.DLL","GetModuleFileNameExA",4,[](Cpu&c)->uint32_t{ std::string path=module_path_for(c.arg(1));
        if(path.empty()){ set_lasterr(c,6); return 0u; }
        uint32_t b=c.arg(2),n=c.arg(3); if(!b||!n) return 0u; uint32_t len=(uint32_t)path.size(); if(len>=n) len=n-1;
        c.write(b,path.c_str(),len); uint8_t z=0; c.write(b+len,&z,1); return len; });
}
