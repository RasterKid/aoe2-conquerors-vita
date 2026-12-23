// win32_shims_user32_d2.cpp -- see win32_shims_user32_d2.h. Helpers
// g_hwnd/g_wndProc/g_msgQ/g_wndCallEcx/g_locp/g_dump_fring/guest_call_stub/
// gread_mb are defined in rt_boot.cpp and exposed via runtime/rt_host.h.
// The real-window-semantics tail (RegisterClass*/CreateWindowExA/the message
// pump/GetKeyState family) used to sit inline in tools/rt_boot.cpp's main(),
// well after this function's original call site; folded in here since it
// shares the exact same USER32 local `U` registration helper and the exact
// same g_hwnd/g_wndProc/g_msgQ state, and no other registration site for any
// of its names sits between the old and new call points (checked: neither
// win32_shims_window_install() nor win32_shims_user32_install() register any
// of them) -- so moving the registration earlier changes nothing observable.
#include "win32_shims_user32_d2.h"
#include "runtime/bridge.h"
#include "runtime/cpu.h"
#include "runtime/rt_host.h"
#include "runtime/scripted_input.h"   // win_activate_once/cmd_poll/g_keyState/d2vita_input_tick
#include "runtime/avi_player.h"       // MCI video window (avi_player.cpp)
#include "runtime/frame_profile.h"    // lw_peek_empty
#include "runtime/text_focus_probe.h" // text_focus_poll (ouverture auto du clavier)
#include "runtime/win32_shims_window.h"  // wx86_get_cursor
#include "runtime/guest_sync.h"       // WxEvent (manual-reset "never signaled" wait)
#include "runtime/guest_scratch.h"    // wx86_scratch_base/size: the relay guard below
#include "platform/vita_present.h"    // d2vita_progress

// AOE timers (win32_shims_aoe.cpp): an armed SetTimer becomes a real WM_TIMER in
// PeekMessageA. Weak on purpose -- some link targets (host tests) pull this unit
// without the AOE one, and then there is simply no timer to report.
extern "C" int aoe_timer_due(uint32_t* hwnd, uint32_t* id) __attribute__((weak));
// MCI_NOTIFY (win32_shims_aoe.cpp): turns the end of the MIDI track into the
// MM_MCINOTIFY the game's window proc waits for. Weak like aoe_timer_due.
extern "C" void aoe_mci_poll(void) __attribute__((weak));
// P6: total presents, so a silent Flip cannot hide frames (ddraw_emul.cpp).
extern "C" uint32_t ddraw_flip_count(void) __attribute__((weak));
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <memory>
#include <string>
#include <vector>
using namespace d2rt;

using KEvent = WxEvent;   // engine (guest_sync.h); same alias as tools/rt_boot.cpp's own

// ---- A3 (2026-12-09): mouse-move accounting --------------------------------
// The left stick injects WM_MOUSEMOVE (scripted_input.cpp -> g_msgQ). Three
// numbers say what happens to it, and they are the difference between "the pad
// never moved the cursor" and "the game throws our moves away":
//   livrees    = handed to the guest by PeekMessageA/GetMessageA
//   dispatchees= reached DispatchMessageA, i.e. the guest kept them
//   refusees   = left in the queue because the guest's FILTERED pump asked for
//                other message ids (never delivered to it at all)
// File scope: the shims outlive install(), so a lambda-local would be lost.
uint32_t g_mvDeliv = 0, g_mvDisp = 0, g_mvRefus = 0;
// TEMP diag (2026-12-21): InvalidateRect / UpdateWindow calls (defined in
// win32_shims_aoe.cpp; extern "C" so the linkage does not depend on which
// language each unit is compiled as).
#ifdef __cplusplus
extern "C" {
#endif
extern "C" { extern uint32_t g_invN; extern uint32_t g_updN; extern uint32_t g_iswN; extern uint32_t g_iswT; extern uint32_t g_paintN; }
#ifdef __cplusplus
}
#endif

// ---- stale click guard (2026-12-09/10: "a click bleeds onto the next screen") --
// The guest pumps its queue only when it is NOT loading, and loading takes
// seconds here (the stall log has 5 s gaps). A press queued just before the
// change of screen therefore waited, and was then delivered to the NEW
// screen: the player aimed at "Campaign" and a control of the next screen
// fired. Every injected mouse event carries the time it was queued (GMsg.us);
// a button event older than D2_CLICKTTL ms is dropped, together with the
// release that belongs to it, and the drop is named in the log.
// D2_CLICKTTL=<ms> changes the bound; 0 turns the guard off.
constexpr uint64_t kClickTtlDefaultUs = 400000ull;   // 400 ms
static bool mouse_button_msg(uint32_t m){ return m==0x201u||m==0x202u||m==0x204u||m==0x205u; }
static uint64_t click_ttl_us(){
    static uint64_t v = 1;                    // 0 = resolved, see below
    static bool done = false;
    if (!done) {
        done = true;
        const char* e = std::getenv("D2_CLICKTTL");
        v = (e && *e) ? (uint64_t)std::strtoul(e, nullptr, 10) * 1000ull : kClickTtlDefaultUs;
    }
    return v;
}
// Runs before the front of the queue is delivered. Cheap when nothing is
// stale: one empty check and one message-id test.
void pump_drop_stale_click(std::deque<GMsg>& q){
    const uint64_t ttl = click_ttl_us();
    if (!ttl) return;
    for (int guard = 0; guard < 16 && !q.empty(); ++guard) {
        const GMsg m = q.front();
        if (!mouse_button_msg(m.msg) || !m.us) return;   // keyboard/timer/undated: never dropped
        const uint64_t now = rt_now_us();
        if (now - m.us <= ttl) return;
        const bool down = (m.msg == 0x201u || m.msg == 0x204u);
        // A stale RELEASE is delivered all the same. Its press already reached
        // the guest, and without the matching up the guest believes the button
        // is STILL HELD -- Empires then ignores every later click. The
        // 2026-12-10 log proves it: two presses dispatched (77 s and 93 s, the
        // second on 'Campaign') and not one WM_LBUTTONUP, so the campaign
        // button never fired. A late up cannot start a control of the new
        // screen: it only ends a press the guest already had.
        if (!down) return;
        q.pop_front();
        // The matching release goes too: a lone WM_LBUTTONUP hit-tests as well.
        if (down)
            for (auto it = q.begin(); it != q.end(); ++it)
                if (it->msg == (m.msg == 0x201u ? 0x202u : 0x205u)) { q.erase(it); break; }
        { static int said = 0; if (said < 20) { ++said;
            char b[144];
            std::snprintf(b, sizeof b,
                "pompe: clic %s perime jete (%llu ms d'attente) — l'ecran a change pendant la file",
                down ? "presse" : "relache", (unsigned long long)((now - m.us) / 1000ull));
            d2vita_progress(b); } }
    }
}

// ---- guest relays: refuse scratch targets, and make them VISIBLE -----------
// Every relay below hands the guest a control transfer: either into a stub the
// runtime builds with misc(), or into a wndproc address the guest itself
// supplied. The scratch region (MISC) is ONE RWX bump range holding both our
// CODE stubs and our DATA (CREATESTRUCT blocks, the hwnd backing struct, COM
// objects and vtables) — so a wrong address that lands in it executes bytes
// that were never code.
//
// That is exactly how 0.2.3+cbe4638c01f6 stopped. It branched to 0x0420068b,
// five bytes before the CreateWindowExA relay stub at 0x04200690, i.e. INSIDE
// that window's CREATESTRUCT: its tail there is 0e 00 00 00 00 — the top byte
// of lpszClassName (a guest stack pointer, 0x0e5f...) followed by the padding
// the builder never writes. The dynarec refused the target ('empty/forbidden
// target block', addr == eip), so this was a bad control target, NOT a missing
// Win32 API: nothing at that point was unimplemented.
//
// Two cheap consequences, applied below:
//   * a proc pointing into MISC can never be guest code, so refusing it turns
//     "execute data" into one named line instead of a dead run;
//   * the relays were silent on console — they printed with std::printf, which
//     reaches nobody on Vita. d2vita_progress() reaches boot_progress.txt AND
//     the boot-line panel, so the next run shows which relay carried which
//     proc/msg/hwnd before anything goes wrong.
//
// File scope on purpose: the shims registered below outlive install(), so a
// closure over a local lambda would dangle.
bool relay_proc_ok(uint32_t proc){
    if(!proc || proc < 0x10000u) return false;                 // NULL / DOS page
    const uint32_t lo = wx86_scratch_base();
    const uint32_t sz = wx86_scratch_size();                   // 0 = unbounded, unknown range
    if(lo && sz && proc >= lo && proc < lo + sz) return false;  // our scratch: data, never code
    return true; }
void relay_note(const char* what, uint32_t proc, uint32_t msg, uint32_t hwnd){
    // The flat 24-line budget was EXHAUSTED at 48 s in the logo2 run: the line
    // for the second video's MM_MCINOTIFY -- the exact transition that stalls --
    // was dropped, together with every message relayed afterwards. The post-logo
    // trace then showed only the eight guest_call_stub slots (0x0420xxxx, our
    // callback redirects) with no message identity, so what the guest was
    // re-sending could not be read at all.
    // Keep the burst bound, then throttle instead of stopping: past 24 lines at
    // most one line per 250 ms, 96 lines total. A 7 Hz redispatch stays legible.
    // Revert: restore `static int n = 0; if(n++ >= 24) return;`.
    // Mouse BUTTON lines ignore the cap. The 2026-12-10 13:46 run shows why:
    // the 24+96 budget was spent on 107 WM_TIMER lines long before the player
    // pressed anything, so the log held not one 0x201/0x202 and could not say
    // whether the release fix worked. Two lines per click is affordable.
    // Revert: drop the `btn` test and always run the cap below.
    const bool btn = (msg == 0x201u || msg == 0x202u || msg == 0x204u || msg == 0x205u);
    static int n = 0; static uint64_t last = 0; static int tail = 0;
    const uint64_t now = rt_now_us();
    if(!btn){
        if(n >= 24){
            if(tail >= 96) return;
            if(last && now - last < 250000ull) return;
            last = now; ++tail;
        } else ++n;
    }
    char m[192];
    std::snprintf(m,sizeof m,"win: %s proc=0x%08x msg=0x%x hwnd=0x%08x",what,proc,msg,hwnd);
    d2vita_progress(m); }
// Last MSG* PeekMessageA/GetMessageA filled (TEMPS, see DispatchMessageA's
// diagnostic): comparing it with the pointer DispatchMessageA receives is what
// separates "the guest dispatches a different/absent MSG" from "our peek wrote
// somewhere the guest does not read back".
static uint32_t g_dmFillPm = 0;
void relay_refuse(const char* what, uint32_t proc, uint32_t msg, uint32_t hwnd){
    static uint32_t seen = 0;                                  // once per distinct bad value
    if(seen == proc) return;
    seen = proc;
    char m[192];
    std::snprintf(m,sizeof m,"win: %s REFUSE proc=0x%08x hors code invite (msg=0x%x hwnd=0x%08x)",
                  what,proc,msg,hwnd);
    d2vita_progress(m); }

// ---- system-class child windows --------------------------------------------
// CreateWindowExA gives a window of a class the guest never registered
// ('STATIC', 'EDIT', 'BUTTON', ...) its own zeroed block and leaves
// g_hwnd/g_wndProc alone. Such a child has NO guest wndproc, and on Windows its
// messages go to the class's own proc, never to the game's main window proc.
//
// 2026-12-10 (EMPIRES, campaign start): the log's last lines are
//   win: CreateWindowExA SANS wndproc class='edit' -> handle enfant 0x042010e0
//   win: SendMessageA proc=0x039ec680 msg=0x30 hwnd=0x042010e0
//   win: CallWindowProcA proc=0x039e79c0 msg=0xb0 hwnd=0x042010e0   <- dies
// i.e. the game asked GetWindowLongA(child, GWL_WNDPROC), got the MAIN window's
// proc back (this port had only one wndproc), and ran that proc on an edit-box
// message for a handle it does not own. Remembering the handles lets the shims
// answer for the child, as the system would.
static std::map<uint32_t,uint32_t> g_childProc;   // child hwnd -> its own proc (0 = none yet)
// Which system-class child holds the focus (0 = the main window). AoE creates
// an 'edit' box for the player name on its New Player screen (log 110 s), and
// the input tick opens the on-screen keyboard when such a child takes the
// focus, so a name can be typed without pressing anything first.
static uint32_t g_childFocus = 0;
// Child hidden by ShowWindow(SW_HIDE): no draw, no click target, no focus.
// Without this the old name box stayed live for the whole run and a click on
// the Age of Kings campaign screen inside its old rect reopened the keyboard.
static std::set<uint32_t> g_childHidden;
// True while the port's keyboard panel is open (src/platform/vita_present.cpp).
// Weak: a build without the presenter still links and keeps the old behaviour.
extern "C" int wx86_edit_open(void) __attribute__((weak));
// ---- minimal 'edit' control model ------------------------------------------
// AoE creates a real EDIT child for the player name (log 110 s) and a real
// program then relies on the OS for three things this port has no control
// class to do: keep the text, let the FOCUSED control receive the typing (on
// Windows the main window never sees those keys), and hand the text back with
// GetWindowTextA / WM_GETTEXT. The model below is the smallest one that
// answers all three honestly. It never invents text: it starts empty and only
// holds what the player typed. The text itself is never logged.
struct EditCtl { std::string text; size_t caret = 0; };
static std::map<uint32_t, EditCtl> g_edit;      // child hwnd -> its text
static EditCtl& edit_of(uint32_t h) { return g_edit[h]; }
static bool edit_char(uint32_t h, uint32_t ch) {
    EditCtl& e = edit_of(h);
    if (ch == 8u) {                                     // Backspace
        if (!e.caret || e.text.empty()) return false;
        e.text.erase(e.caret - 1, 1);
        --e.caret;
        return true;
    }
    if (ch < 0x20u || ch > 0x7Eu || e.text.size() >= 64u) return false;   // 64 like an AoE name
    e.text.insert(e.text.begin() + (long)e.caret, (char)ch);
    ++e.caret;
    return true;
}
// Screen space of a system-class child, as CreateWindowExA was told it
// (parent client coordinates). Kept because the port must draw the text of an
// 'edit' control itself: EMPIRES presents no frame once it creates that child,
// so its EDIT never paints, and the name the player typed would stay invisible.
struct ChildRect { int x, y, w, h; };
static std::map<uint32_t,ChildRect> g_childRect;
extern "C" int wx86_child_rect(uint32_t h, int* x, int* y, int* w, int* ht) {
    if (g_childHidden.count(h)) return 0;
    auto it = g_childRect.find(h);
    if (it == g_childRect.end()) return 0;
    if (x) *x = it->second.x; if (y) *y = it->second.y;
    if (w) *w = it->second.w; if (ht) *ht = it->second.h;
    return 1;
}
// Every 'edit' child that HOLDS TEXT and has a known rectangle, for the
// port's own drawing (vita_present.cpp kb_edit_draw). Indexed, because the
// drawing code must not include this file's maps. The FOCUS is not part of the
// filter on purpose: EMPIRES' dialog moves the focus away the moment its OK
// runs (and on every click elsewhere), and while the focus was the gate, the
// text the guest had already read back vanished from the screen at the exact
// moment it mattered. The text is the port's own copy of what the guest typed
// -- nothing is invented, and nothing is drawn for an empty box.
// Returns 0 past the last box.
extern "C" int wx86_child_box(int i, uint32_t* h, int* x, int* y, int* w, int* ht) {
    if (i < 0) return 0;
    int k = 0;
    for (auto it = g_edit.begin(); it != g_edit.end(); ++it) {
        if (it->second.text.empty()) continue;
        if (g_childHidden.count(it->first)) continue;
        auto r = g_childRect.find(it->first);
        if (r == g_childRect.end()) continue;
        if (k++ != i) continue;
        if (h) *h = it->first;
        if (x) *x = r->second.x; if (y) *y = r->second.y;
        if (w) *w = r->second.w; if (ht) *ht = r->second.h;
        return 1;
    }
    return 0;
}
// Window long storage, file scope so the edit-relay probe can read back what
// the guest stored (GWL_USERDATA = -21). Key: (hwnd<<32)|index.
static std::map<uint64_t,uint32_t> g_winLong;
static uint32_t win_long_get(uint32_t h, int32_t idx){
    const uint64_t k=((uint64_t)h<<32)|(uint32_t)idx;
    auto it=g_winLong.find(k); return it==g_winLong.end()?0u:it->second; }
static bool is_child_hwnd(uint32_t h){ return h && g_childProc.find(h)!=g_childProc.end(); }
static uint32_t child_wndproc(uint32_t h){ auto it=g_childProc.find(h); return it==g_childProc.end()?0u:it->second; }
static void child_window_note(uint32_t h){ if(h) g_childProc.emplace(h,0u); }

extern "C" uint32_t wx86_child_focus(void) { return g_childFocus; }
// True for a system-class child hwnd (EDIT/STATIC created by the guest). The
// USER32!GetParent shim (win32_shims_aoe.cpp) answers g_hwnd for these.
extern "C" int wx86_child_is(uint32_t h) { return is_child_hwnd(h) ? 1 : 0; }
// DestroyWindow on a system-class child (win32_shims_aoe.cpp, installed last):
// retire the whole model so a dead edit box cannot draw, take focus or reopen
// the on-screen keyboard.
extern "C" void wx86_child_destroy(uint32_t h) {
    if (!is_child_hwnd(h)) return;
    g_childProc.erase(h);
    g_childRect.erase(h);
    g_childHidden.erase(h);
    g_edit.erase(h);
    for (auto it = g_winLong.begin(); it != g_winLong.end(); ) {
        if ((uint32_t)(it->first >> 32) == h) it = g_winLong.erase(it); else ++it;
    }
    if (g_childFocus == h) g_childFocus = 0;
    static int nd = 0; if (nd < 16) { ++nd; char m[160];
        std::snprintf(m, sizeof m, "edit: enfant detruit hwnd=0x%08x (modele retire)", h);
        d2vita_progress(m); }
}
// Text of a system-class child, NUL-terminated, in `buf` (cap bytes). Returns
// the FULL length, as GetWindowTextA does. 0 for a handle with no text.
extern "C" uint32_t wx86_child_text(uint32_t h, char* buf, int cap) {
    if (!buf || cap <= 0) return 0;
    buf[0] = 0;
    auto it = g_edit.find(h);
    if (it == g_edit.end()) return 0;
    const std::string& t = it->second.text;
    const size_t n = t.size() < (size_t)(cap - 1) ? t.size() : (size_t)(cap - 1);
    if (n) std::memcpy(buf, t.data(), n);
    buf[n] = 0;
    return (uint32_t)t.size();
}

// SetWindowTextA on a system-class child: the Save Game dialog fills the name
// box with the clicked save's name this way. The generic winx86 shim is a
// no-op (win32_shims_window.cpp), so the write must land in this model or the
// box stays empty and OK answers "You must enter a name to save the game."
// Returns 1 when the handle is a known child, 0 otherwise.
extern "C" int wx86_child_set_text(uint32_t h, const char* s) {
    if (!h || !is_child_hwnd(h)) return 0;
    EditCtl& e = edit_of(h);
    e.text.clear();
    if (s) { const size_t n = std::strlen(s); e.text.assign(s, n > 64u ? 64u : n); }
    e.caret = e.text.size();
    static int nlog = 0;
    if (nlog < 16) { ++nlog; char m[128];
        std::snprintf(m, sizeof m, "edit: SetWindowTextA h=0x%08x -> %u caractere(s)",
                      h, (unsigned)e.text.size());
        d2vita_progress(m); }
    return 1;
}

// ---- the EDIT class behind the guest's subclass -----------------------------
// EMPIRES creates a real EDIT child and SUBCLASSES it:
//   SetWindowLongA(h,-4,0x039ec680), a thunk that loads GWLP_USERDATA and calls
//   FUN_004ecdd0. That proc validates every character (FUN_004ed200), tracks
//   the caret with EM_GETSEL (0xB0), and turns WM_KEYDOWN VK_RETURN into the
//   dialog's OK (vtable+0xb4) and VK_ESCAPE into cancel. When its message is
//   one it accepts, it calls CallWindowProcA(savedProc=0, ...) to let the real
//   EDIT control store it -- which lands here.
// Answering these messages is what makes the subclass chain usable at all; the
// text model alone let the name reach GetWindowTextA but Return did nothing.
// One log line per message, 64 max: that line is the proof the chain ran.
static uint32_t child_edit_msg(Cpu& c, const char* what, uint32_t h, uint32_t msg,
                               uint32_t wp, uint32_t lp){
    uint32_t ret = 0;
    switch (msg) {
    case 0x0Cu: {                                       // WM_SETTEXT
        EditCtl& e = edit_of(h); e.text.clear();
        if (lp) { const std::string t = gread_mb(c, lp, -1);
                  const size_t k = t.size() > 64u ? 64u : t.size();
                  e.text.assign(t.c_str(), k); }
        e.caret = e.text.size(); ret = 1u; break; }
    case 0x0Du: {                                       // WM_GETTEXT
        char tmp[72]; const uint32_t n = wx86_child_text(h, tmp, sizeof tmp);
        if (lp && wp) { uint32_t k = n; if (k + 1u > wp) k = wp - 1u;
                        if (k) c.write(lp, (const uint8_t*)tmp, k);
                        const uint8_t z = 0; c.write(lp + k, &z, 1); }
        ret = n; break; }
    case 0x0Eu: {                                       // WM_GETTEXTLENGTH
        char tmp[72]; ret = wx86_child_text(h, tmp, sizeof tmp); break; }
    case 0xB0u: {                                       // EM_GETSEL
        EditCtl& e = edit_of(h);
        if (wp) c.write_u32(wp, (uint32_t)e.caret);
        if (lp) c.write_u32(lp, (uint32_t)e.caret);
        ret = (((uint32_t)e.caret & 0xFFFFu) << 16) | ((uint32_t)e.caret & 0xFFFFu); break; }
    case 0xB1u: {                                       // EM_SETSEL
        EditCtl& e = edit_of(h);
        const int32_t p = (int32_t)wp;
        if (p >= 0) e.caret = (size_t)p > e.text.size() ? e.text.size() : (size_t)p;
        ret = 1u; break; }
    case 0x102u:                                        // WM_CHAR
        ret = edit_char(h, wp) ? 1u : 0u; break;
    case 0x100u:                                        // WM_KEYDOWN
        if (wp == 0x08u) ret = edit_char(h, 8u) ? 1u : 0u;
        else if (wp == 0x2Eu) { EditCtl& e = edit_of(h); e.text.clear(); e.caret = 0; ret = 1u; }
        else ret = 0u;      // VK_RETURN / VK_ESCAPE belong to the guest proc
        break;
    default: break;
    }
    static int nlog = 0;
    if (nlog < 64) { ++nlog; char m[220];
        std::snprintf(m, sizeof m,
            "edit: %s hwnd=0x%08x msg=0x%03x wp=0x%08x lp=0x%08x -> %u%s",
            what, h, msg, wp, lp, ret, nlog == 64 ? " (suite muette)" : "");
        d2vita_progress(m); }
    return ret;
}

void win32_shims_user32_d2_install(Bridge& br){
    bool trace = getenv("TRACE")!=nullptr;
    // wsprintfA/wvsprintfA are NOT registered here: rt_boot.cpp registers them
    // under the same key, so any body added here would be dead (shadowed).
    // The live implementation is rt_boot.cpp's local `fmtA` formatter, which is
    // NOT equivalent to a full do_wsprintf: it bounds output to 1024 bytes and
    // guards the buffer and null %s, but does not handle %p.

    // USER32 stdcall (added as the boot reaches them).
    auto U=[&](const char* name,uint32_t ac,std::function<uint32_t(Cpu&)> fn){
        std::string tag=std::string("USER32.dll!")+name;
        Shim s; s.argc=ac; s.stdcall_cleanup=true; s.tag=tag;
        if(trace||getenv("TRACEAFTER"))
            s.fn=[fn,tag,trace](Cpu&c){ uint32_t r=fn(c); if(trace||g_traceOn) std::printf("    %3d %-40s -> 0x%08x\n",++g_calls,tag.c_str(),r); return r; };
        else s.fn=std::move(fn);
        br.register_shim("USER32.dll",name,s);
    };
    U("MessageBoxA",4,[](Cpu&c){ uint32_t txt=c.arg(1),cap=c.arg(2),ty=c.arg(3);
        uint32_t caller=c.read_u32(c.reg(R_ESP));   // return address at trap entry
        std::string t=txt?gread_mb(c,txt,-1):"(null)";
        std::string capS=cap?gread_mb(c,cap,-1):"(null)";
        std::printf("  [MessageBoxA] type=0x%x caption=\"%s\" caller=%s\n  text: %s\n",
            ty, capS.c_str(), g_locp?(*g_locp)(caller).c_str():"?", t.c_str());
        // The only place D2's OWN error dialogs surface (missing/corrupt data
        // file, CD check, etc.) -- printf alone is invisible on console, so
        // without this line these never reach boot_progress.txt either.
        //
        // AN EMPTY `dialogue:` IS NOT WHAT IT LOOKS LIKE. Three unrelated
        // causes produce the same line, and the text alone cannot separate
        // them:
        //   (a) the guest really passed "";
        //   (b) the pointer is not readable AT ALL -- silent here, because
        //       wx86_gread_mb's byte loop reads through Cpu::read, which
        //       yields 0 outside the arena, so an unmapped pointer returns
        //       "" instead of faulting;
        //   (c) the buffer was filled by a resource call this runtime answers
        //       with nothing: LoadStringA (win32_shims_user32.cpp:28) writes
        //       one NUL and returns 0, so a caption or text taken from the
        //       EXE's string table is empty BY CONSTRUCTION.
        // The raw pointers, a readability verdict, the first bytes at each
        // and the caller's RVA separate the three in a single line -- e.g.
        // "txt=0x0073f4a0[lu:00000000...]" is (c)/(a), "[HORS:...]" is (b).
        auto memv=[&c](uint32_t p)->const char*{
            if(!p) return "null";
            return c.hostptr(p,1)?"lu":"HORS"; };
        auto hexd=[&c](uint32_t p,char* o,size_t n){
            o[0]=0; if(!p || !c.hostptr(p,1)) return;
            uint8_t b[16]; c.read(p,b,16); size_t w=0;
            for(int i=0;i<16 && w+3<n;i++) w+=(size_t)std::snprintf(o+w,n-w,"%02x",b[i]); };
        auto iconof=[ty]()->const char*{ const uint32_t k=ty&0xF0u;
            return k==0x10?"stop":k==0x20?"question":k==0x30?"exclam":k==0x40?"info":"aucune"; };
        char ht[40], hc[40], m[460]; hexd(txt,ht,sizeof ht); hexd(cap,hc,sizeof hc);
        static int mbn=0; ++mbn;
        std::snprintf(m,sizeof m,
            "dialogue: \"%s\" -- %s | MessageBoxA#%d txt=0x%08x[%s:%s] cap=0x%08x[%s:%s] "
            "type=0x%x(icone=%s) hwnd=0x%08x appelant=%s(+0x%x) -> IDOK(1)",
            capS.c_str(), t.c_str(), mbn,
            txt, memv(txt), ht, cap, memv(cap), hc,
            ty, iconof(), c.arg(0),
            g_locp?(*g_locp)(caller).c_str():"?", g_d2base?caller-g_d2base:caller);
        d2vita_progress(m); d2_crashlog("%s",m);   // also durable: this dialog is the guest's own reason for quitting
        static int mb=0; if(t.find("Expansion")!=std::string::npos && mb++==0){
            if(g_dump_fring) g_dump_fring(); }
        return 1u; });
    // These must not return 0 ("no active/foreground window"): our window IS
    // the only one and has focus. A game that checks foreground status before
    // handling keyboard input would otherwise discard every keystroke while
    // still letting mouse input through (it arrives via a different path).
    U("GetForegroundWindow",0,[](Cpu&){ return g_hwnd; });
    U("GetActiveWindow",0,[](Cpu&){ return g_hwnd; });
    // IsWindow is NOT registered here: the generic winx86 USER32 unit installs
    // AFTER this one (rt_boot.cpp) and answers 0, so a body here is dead. The
    // live implementation is in win32_shims_aoe.cpp (installed last).
    // GWL_WNDPROC subclassing (D2Win hooks the window for its UI): route future
    // dispatches to the NEW proc and hand back the old one for chaining.
    // Window long storage: index -4 is GWL_WNDPROC (subclassing); all other
    // indices (GWL_USERDATA=-21, and the window's extra bytes 0,4,8... that D2
    // allocates via cbWndExtra) are per-(hwnd,index) slots the game writes and
    // reads back — commonly its C++ window-object pointer, which the wndproc
    // dereferences. Returning 0 there made the wndproc deref a bad pointer.
    // g_winLong is file scope (see win_long_get): the edit-relay probe reads it.
    U("SetWindowLongA",3,[](Cpu&c)->uint32_t{ uint32_t h=c.arg(0); int32_t idx=(int32_t)c.arg(1);
        // The emulated MCI window's GWL_WNDPROC is the guest's MCI notification
        // proc, NOT the game's window proc: storing it in g_wndProc would send
        // every later dispatch to the video callback.
        if(idx==-4 && avi_is_mci_window(h)){ uint32_t old=avi_notify_proc(); avi_set_notify_proc(c.arg(2)); return old; }
        // Subclassing a system child stays with that child. Taking it as the
        // main window's proc would send every later dispatch to a control's
        // handler -- the MCI window case above, one level down.
        if(idx==-4 && is_child_hwnd(h)){ uint32_t old=child_wndproc(h); if(c.arg(2)) g_childProc[h]=c.arg(2); return old; }
        if(idx==-4 && c.arg(2)){ uint32_t old=g_wndProc; g_wndProc=c.arg(2);
            std::printf("    [win] SetWindowLongA GWL_WNDPROC -> 0x%08x (was 0x%08x)\n",g_wndProc,old);
            return old; }
        uint64_t k=((uint64_t)h<<32)|(uint32_t)idx; uint32_t old=g_winLong.count(k)?g_winLong[k]:0;
        g_winLong[k]=c.arg(2); return old; });
    U("GetWindowLongA",2,[](Cpu&c)->uint32_t{ uint32_t h=c.arg(0); int32_t idx=(int32_t)c.arg(1);
        if(idx==-4 && avi_is_mci_window(h)) return avi_notify_proc();
        // A system child has its own (absent) proc, never the main window's:
        // handing g_wndProc back is what made the guest run the game's proc on
        // 0x30/0xb0 for a handle it does not own.
        if(idx==-4) return is_child_hwnd(h) ? child_wndproc(h) : g_wndProc;
        uint64_t k=((uint64_t)h<<32)|(uint32_t)idx; return g_winLong.count(k)?g_winLong[k]:0u; });
    // CallWindowProcA(prevProc,hwnd,msg,wp,lp): invoke the given proc via a
    // guest stub (same mechanism as DispatchMessageA).
    U("CallWindowProcA",5,[&br](Cpu&c)->uint32_t{
        // A system child has no guest proc: reaching here for one means the
        // guest took g_wndProc from GetWindowLongA for THAT handle (see
        // g_childProc). Answer instead of running the main window's proc on a
        // message that belongs to a control.
        if(is_child_hwnd(c.arg(1)))
            return child_edit_msg(c,"CallWindowProcA",c.arg(1),c.arg(2),c.arg(3),c.arg(4));
        uint32_t proc=c.arg(0); if(!proc) return 0u;
        uint32_t retaddr=c.read_u32(c.reg(R_ESP));
        if(!relay_proc_ok(proc)){ relay_refuse("CallWindowProcA",proc,c.arg(2),c.arg(1)); return 0u; }
        relay_note("CallWindowProcA",proc,c.arg(2),c.arg(1));
        // Data-driven stub slots shared with DispatchMessageA (SMC-safe).
        br.redirect_next(guest_call_stub(c,proc,c.arg(1),c.arg(2),c.arg(3),c.arg(4),retaddr));
        return 0u; });
    // PostMessageA / SendMessageA must actually deliver the message: D2 uses
    // SendMessageA to notify its own window of chosen menu actions (e.g. save
    // and exit), so silently discarding it while reporting success breaks
    // that action.
    // Post: enqueue, the game's pump will dispatch it like any other message.
    U("PostMessageA",4,[](Cpu&c)->uint32_t{
        // DIAG pause (2026-12-21): WM_USER commands (0x400) carry the game's
        // own pause / resume / quit notices. Log the first 40 sent.
        if(c.arg(1)==0x400u){ static int np=0; if(np<40){ ++np;
            jpline("win: PostMessageA(WM_USER) wp=0x%08x lp=0x%08x (#%d)", c.arg(2), c.arg(3), np); } }
        g_msgQ.push_back({c.arg(1),c.arg(2),c.arg(3)}); g_injN++; return 1u; });
    // Send is SYNCHRONOUS by definition -- call the window right away and
    // return ITS result. Same mechanism as CallWindowProcA/DispatchMessageA
    // above (guest stub, round-robin slots, ecx = end-of-hook-chain marker);
    // the 0 returned here gets overwritten by the stub.
    U("SendMessageA",4,[&br](Cpu&c)->uint32_t{
        // Messages to the emulated MCI window belong to MCIWnd, not to the
        // game: 0x46c (MCIWNDM_PLAYFROM) is what starts an intro. Checked
        // before g_wndProc so video works even if the game has no wndproc.
        if(avi_is_mci_window(c.arg(0))) return avi_message(c,c.arg(1),c.arg(2),c.arg(3));
        // A system-class child (see g_childProc) answers for itself: WM_SETFONT
        // 0x30 / EM_SETSEL 0xb0 / EM_GETSEL 0xb1 belong to the control's proc
        // and this runtime has none to run.
        if(is_child_hwnd(c.arg(0))){
            // The messages that fill and read a control's text answer for
            // themselves (see the edit model above); everything else stays
            // absorbed as before.
            const uint32_t h=c.arg(0), msg=c.arg(1), wp=c.arg(2), lp=c.arg(3);
            // The EDIT class answers the text messages itself now, EM_GETSEL and
            // EM_SETSEL included, and logs its answer (see child_edit_msg).
            return child_edit_msg(c,"SendMessageA",h,msg,wp,lp); }
        // DIAG pause (2026-12-21): WM_USER commands (0x400) carry the game's
        // own pause / resume notices. Log the first 40 sent to the game.
        if(c.arg(1)==0x400u){ static int ns=0; if(ns<40){ ++ns;
            jpline("win: SendMessageA(WM_USER) wp=0x%08x lp=0x%08x (#%d)", c.arg(2), c.arg(3), ns); } }
        if(!g_wndProc) return 0u;
        uint32_t hwnd=c.arg(0); if(!hwnd) hwnd=g_hwnd;
        if(!relay_proc_ok(g_wndProc)){ relay_refuse("SendMessageA",g_wndProc,c.arg(1),hwnd); return 0u; }
        relay_note("SendMessageA",g_wndProc,c.arg(1),hwnd);
        if(g_d2base) g_wndCallEcx=c.read_u32(g_d2base+0x3d55d8);
        uint32_t retaddr=c.read_u32(c.reg(R_ESP));
        br.redirect_next(guest_call_stub(c,g_wndProc,hwnd,c.arg(1),c.arg(2),c.arg(3),retaddr));
        return 0u; });

    // ---- real window semantics ------------------------------------------------
    // RegisterClass keeps the game's wndproc; CreateWindowExA dispatches
    // WM_NCCREATE + WM_CREATE to it synchronously (as Windows does) via a guest
    // stub (we can't nest the emulator inside a trap hook).
    // U() previously lived higher up before USER32 was extracted into winx86;
    // redefined HERE identically. What was purely generic (stateless window,
    // rect, cursor, paint, screen keys...) moved to winx86 via
    // win32_shims_window_install(); what stays here is genuinely tied to
    // shared window/wndproc state (g_hwnd/g_wndProc/g_msgQ/g_wndClass) or to
    // d2vita's real-time message pump (RegisterClass*/CreateWindowExA via
    // misc(), ShowWindow/PeekMessageA/GetMessageA/DispatchMessageA — the
    // latter hardcodes g_wndCallEcx=*(g_d2base+0x3d55d8), a Game.exe RVA), as
    // well as GetKeyState/GetAsyncKeyState/GetKeyboardState (g_keyState is
    // written by d2vita's scripted injection at 6+ sites — an input surface
    // already known to regress).
    static std::map<std::string,uint32_t> g_wndClass;   // class name -> wndproc VA
    U("RegisterClassA",1,[](Cpu&c){ uint32_t wc=c.arg(0);
        uint32_t proc=c.read_u32(wc+4); std::string name=gread_mb(c,c.read_u32(wc+36),-1);
        g_wndClass[name]=proc; std::printf("    [win] RegisterClassA '%s' wndproc=0x%08x\n",name.c_str(),proc);
        return 0xC001u; });
    U("RegisterClassExA",1,[](Cpu&c){ uint32_t wc=c.arg(0);
        uint32_t proc=c.read_u32(wc+8); std::string name=gread_mb(c,c.read_u32(wc+40),-1);
        g_wndClass[name]=proc; return 0xC002u; });
    U("CreateWindowExA",12,[&br](Cpu&c)->uint32_t{
        std::string cls=gread_mb(c,c.arg(1),-1);
        uint32_t proc = g_wndClass.count(cls)?g_wndClass[cls]:0;
        // HWND must be a VALID guest pointer: 1.14d's window/message code
        // dereferences it (D2 stores window state at the HWND). A fake handle
        // (0x85000001, unmapped) faulted on the first mouse message. Back it
        // with a zeroed guest struct so derefs read zeros. Allocated once.
        static uint32_t hwnd = 0; if(!hwnd){ hwnd = misc(0x400);
            std::vector<uint8_t> z(0x400,0); c.write(hwnd,z.data(),0x400); }
        // The class's proc comes from the guest; a bad one would be relayed as
        // a code address into scratch DATA (see the guard's comment above).
        const bool known = (proc != 0);           // class registered by the guest?
        if(proc && !relay_proc_ok(proc)){ relay_refuse("CreateWindowExA",proc,0,hwnd); proc=0; }
        else if(proc) relay_note("CreateWindowExA",proc,0,hwnd);
        // A window whose class this runtime never registered is a SYSTEM class
        // ('STATIC', 'BUTTON', ...): Windows gives it its own handle and the
        // system's proc, and it is NOT the game's window. EMPIRES does exactly
        // that at guest 0x039c51b6 (file offset 0x4c51b6): CreateWindowExA(0,
        // "STATIC", "InputDisabledWindow", WS_CHILD(0x40000000), 0,0,1,1,
        // hWndParent = the game's hwnd, ...) -- and STORES the result at
        // [screen+0xb4]. Treating that call as the main window (returning
        // g_hwnd and clearing g_wndProc) is what silenced every
        // DispatchMessageA from 43 s on in 0.2.3+3df85c86553a: sans-wndproc
        // 91/187/264, relayes=0, WM_PAINT 0x00f and WM_TIMER 0x113 all dropped.
        // Give each such call its OWN zeroed block and leave g_hwnd/g_wndProc
        // untouched. Cost: one 1 KiB scratch block per call (misc() is a bump
        // allocator), so the count is reported once past 8 -- AOE creates one,
        // and only a guest that loops on CreateWindowExA can grow this.
        if(!proc){
            const uint32_t child = misc(0x400);
            if(child){ std::vector<uint8_t> z(0x400,0); c.write(child,z.data(),0x400); child_window_note(child);
                int cx = (int)(int16_t)c.arg(4), cy = (int)(int16_t)c.arg(5);
                // CHILD COORDINATES ARE PARENT-CLIENT, NOT SCREEN.
                // The 2026-12-14 screenshots show the port's white name box over
                // the "Single Player Menu" title, while the game's own Name field
                // sits 150 px right and 181 px down. The log gives the box's game
                // rect as (41,111): EMPIRES creates the 'edit' at (41,111) inside
                // a dialog whose client origin is (150,181), and Windows adds them
                // -- 41+150=191, 111+181=292 -- which is exactly where the field
                // is drawn. The port stored the raw pair, so every child it draws
                // for the guest (the name box) lands at the wrong place.
                // Fix: add the parent's origin when the parent is a child this
                // port already knows. A parent it does not know keeps the old
                // behaviour, so no other dialog moves.
                const uint32_t par = c.arg(8);
                auto pr = g_childRect.find(par);
                if (par && pr != g_childRect.end()) {
                    cx += pr->second.x; cy += pr->second.y;
                    static int npo = 0; if (npo < 4) { ++npo; char m[176];
                        std::snprintf(m, sizeof m,
                            "win: enfant 0x%08x dans le parent 0x%08x +(%d,%d) -> jeu=(%d,%d)",
                            child, par, pr->second.x, pr->second.y, cx, cy);
                        d2vita_progress(m); } }
                g_childRect[child] = ChildRect{ cx, cy,
                                                (int)(int32_t)c.arg(6), (int)(int32_t)c.arg(7) }; }
            static int nchild = 0; ++nchild;
            if(!known){ static int cmiss=0; if(cmiss<8){ ++cmiss; char wm[220];
                std::snprintf(wm,sizeof wm,"win: CreateWindowExA SANS wndproc class='%s' -> handle enfant 0x%08x (g_hwnd/g_wndProc inchanges)",
                              cls.c_str(), child);
                d2vita_progress(wm); } }
            else if(nchild==9){ char wm[220];
                std::snprintf(wm,sizeof wm,"win: CreateWindowExA: 9e handle enfant (proc refuse) -- surveiller la zone MISC (0x400 par appel)");
                d2vita_progress(wm); }
            std::printf("    [win] CreateWindowExA class='%s' title='%s' -> handle enfant 0x%08x (aucun wndproc)\n",
                cls.c_str(), gread_mb(c,c.arg(2),-1).c_str(), child);
            return child; }
        // MAIN WINDOW. Only a window that carries a real proc may own the
        // dispatch state, and only the first one does: a later window that DOES
        // have a proc (a child of a registered class) must not take it over
        // either. A genuine top-level re-creation (hWndParent == 0, arg 8) is
        // allowed to refresh it, so a guest that recreates its window with a
        // new class still dispatches to the new proc.
        if(g_wndProc==0 || c.arg(8)==0){ g_hwnd=hwnd; g_wndProc=proc; }
        std::printf("    [win] CreateWindowExA class='%s' title='%s' wndproc=0x%08x -> hwnd=0x%08x\n",
            cls.c_str(), gread_mb(c,c.arg(2),-1).c_str(), proc, hwnd);
        uint32_t retaddr=c.read_u32(c.reg(R_ESP));   // call-site return (before cleanup)
        if(proc){
            // CREATESTRUCT for WM_CREATE
            uint32_t cs=misc(0x30);
            c.write_u32(cs+0x00,c.arg(11));           // lpCreateParams
            c.write_u32(cs+0x04,c.arg(10));           // hInstance
            c.write_u32(cs+0x0c,c.arg(8));            // hwndParent
            c.write_u32(cs+0x10,c.arg(7)); c.write_u32(cs+0x14,c.arg(6)); // cy,cx
            c.write_u32(cs+0x18,c.arg(5)); c.write_u32(cs+0x1c,c.arg(4)); // y,x
            c.write_u32(cs+0x20,c.arg(3));            // style
            c.write_u32(cs+0x24,c.arg(2)); c.write_u32(cs+0x28,c.arg(1)); // name, class
            // guest stub: wndproc(h,WM_NCCREATE,0,&cs); wndproc(h,WM_CREATE,0,&cs);
            // mov eax,hwnd; push retaddr; ret
            uint32_t st=misc(0x40); std::vector<uint8_t> b;
            auto P32=[&](uint8_t op,uint32_t v){ b.push_back(op); for(int i=0;i<4;i++) b.push_back((v>>(8*i))&0xff); };
            auto CALL=[&](){ b.push_back(0xB8); uint32_t v=proc; for(int i=0;i<4;i++) b.push_back((v>>(8*i))&0xff); b.push_back(0xFF); b.push_back(0xD0); };
            P32(0x68,cs); b.push_back(0x6A); b.push_back(0x00); P32(0x68,0x81); P32(0x68,hwnd); CALL();
            P32(0x68,cs); b.push_back(0x6A); b.push_back(0x00); b.push_back(0x6A); b.push_back(0x01); P32(0x68,hwnd); CALL();
            P32(0xB8,hwnd); P32(0x68,retaddr); b.push_back(0xC3);
            c.write(st,b.data(),(uint32_t)b.size());
            br.redirect_next(st);
        }
        return hwnd; });
    U("UnregisterClassA",2,[](Cpu&){ return 1u; });
    // WINDOW ACTIVATION — fixes "no key does anything". On Windows, showing a
    // top-level window ACTIVATES it, and the system then sends it
    // WM_ACTIVATEAPP, WM_ACTIVATE, then WM_SETFOCUS. This runtime created the
    // window but never sent those three messages: D2Win's internal "window
    // has focus" flag stayed 0, and its keyboard handler drops every key
    // while it is 0. The mouse doesn't consult that flag, which is why
    // keyboard input alone was dead. Only sent once, on first show: Windows
    // doesn't re-activate on every call.
    //
    // The three messages are delivered SYNCHRONOUSLY, inside ShowWindow, as
    // Windows sends them -- not queued for the next pump. Queued, they
    // arrived once D2 was already in its menus, where D2Client's handler for
    // WM_ACTIVATEAPP (Game+0xf9f20, table Game+0x32dda0) "restores" the music
    // volume it saves on DEACTIVATION ([0x7d55f8]) -- never saved, so 0 --
    // and writes it to the registry: the music volume was reset to 0 at
    // every launch (Discord, 06/10/2026; qemu: Music Volume 50 -> 0 with the
    // queued message, kept at 50 without it). The first pump stays a safety
    // net if the game never calls ShowWindow.
    U("ShowWindow",2,[&br](Cpu&c)->uint32_t{
        { const uint32_t h=c.arg(0); const int cmd=(int)c.arg(1);
          if(is_child_hwnd(h)){
              static int nsw=0;
              if(cmd==0){ g_childHidden.insert(h); if(g_childFocus==h) g_childFocus=0;
                  if(nsw<8){ ++nsw; char m[128];
                      std::snprintf(m,sizeof m,"edit: enfant masque hwnd=0x%08x (SW_HIDE)",h);
                      d2vita_progress(m); } }
              else { g_childHidden.erase(h);
                  if(nsw<8){ ++nsw; char m[128];
                      std::snprintf(m,sizeof m,"edit: enfant affiche hwnd=0x%08x (cmd=%d)",h,cmd);
                      d2vita_progress(m); } }
              return 1u; } }
        if(c.arg(1)==0 /* SW_HIDE */) return 1u;
        if(!g_wndProc || !win_activate_claim()){ win_activate_once(); return 1u; }
        if(!relay_proc_ok(g_wndProc)){ relay_refuse("ShowWindow",g_wndProc,0,g_hwnd); return 1u; }
        relay_note("ShowWindow",g_wndProc,0,g_hwnd);
        if(g_d2base) g_wndCallEcx=c.read_u32(g_d2base+0x3d55d8);   // as DispatchMessageA
        const uint32_t ra=c.read_u32(c.reg(R_ESP));
        // wndproc(WM_ACTIVATEAPP,TRUE) -> wndproc(WM_ACTIVATE,WA_ACTIVE)
        // -> wndproc(WM_SETFOCUS) -> back to the caller. EAX = the last
        // wndproc's result (0): ShowWindow returns 0 for a window that was
        // hidden, which this one was.
        const uint32_t s3=guest_call_stub(c,g_wndProc,g_hwnd,0x0007,0,0,ra);
        const uint32_t s2=guest_call_stub(c,g_wndProc,g_hwnd,0x0006,1,0,s3);
        const uint32_t s1=guest_call_stub(c,g_wndProc,g_hwnd,0x001C,1,0,s2);
        br.redirect_next(s1);
        // A shown window is painted: Windows queues WM_PAINT for it, and a
        // message-driven guest (EMPIRES) draws on exactly that. Once only -- a
        // window is not repainted by repeated ShowWindow calls.
        { static bool painted=false; if(!painted){ painted=true;
              g_msgQ.push_back({0x0Fu,0u,0u}); } }   // WM_PAINT
        return 0u; });
    U("SetFocus",1,[](Cpu&c)->uint32_t{
        // Remember the focused child (see g_childFocus). A handle this shim
        // does not know (0, the main window, a stale one) clears it.
        const uint32_t h=c.arg(0);
        const uint32_t nf = is_child_hwnd(h) ? h : 0u;
        if (nf != g_childFocus) { static int nfoc = 0; if (nfoc < 16) { ++nfoc; char m[128];
            std::snprintf(m, sizeof m, "edit: focus 0x%08x -> 0x%08x (hwnd=0x%08x)",
                          g_childFocus, nf, h);
            d2vita_progress(m); } }
        g_childFocus = nf;
        return g_hwnd; });
    // Real message pump: injected events queue in g_msgQ; the game's own
    // Peek/Get/Dispatch loop delivers them to the captured Blizzard wndproc.
    // MSG.time must be on the SAME clock the guest reads via GetTickCount
    // (0x10000+virt_ms+g_tick) — D2Win's keyboard handler gates on message
    // timestamps, and a raw g_tick stamp looks aeons in the past.
    auto fillMsg=[](Cpu&c,uint32_t pm,const GMsg&m){
        uint32_t now = tick_now(c);
        c.write_u32(pm+0x00,g_hwnd); c.write_u32(pm+0x04,m.msg);
        c.write_u32(pm+0x08,m.wp);   c.write_u32(pm+0x0c,m.lp);
        uint32_t cx,cy; wx86_get_cursor(&cx,&cy);
        c.write_u32(pm+0x10,now); c.write_u32(pm+0x14,cx); c.write_u32(pm+0x18,cy); };
    U("PeekMessageA",5,[fillMsg,&br](Cpu&c){ g_pmN++; if(g_pmN==1){ std::printf("  [ref] first pump at reads=%llu\n",(unsigned long long)g_readN); win_activate_once(); }
        // TEMP diag (one line per 5 s, 12 lines): what the pump is actually
        // being asked and answered. Without it a guest stuck in a pump loop is
        // indistinguishable from one stuck elsewhere -- both look like a few
        // PROLOG lines per second. Delete with the three counters below.
        static uint32_t pcAll=0, pcEmpty=0, pcDeliv=0, pcTimer=0, pcPaint=0; static uint64_t pcT0=0;
        ++pcAll;
        if(aoe_mci_poll) aoe_mci_poll();          // end of a MIDI track -> MM_MCINOTIFY
        // D2_PUMPSTAT=<n>: how many of these 5 s windows to print. The shipped
        // value is 12; a long run needs more, because in EMPIRES this line is
        // the only measure of the game's loop rate (appels/5 s) and of how many
        // frames the presenter really produced (present=).
        { const uint64_t nowU=rt_now_us(); if(!pcT0) pcT0=nowU;
          if(nowU-pcT0>=5000000ull){ pcT0=nowU; static int lines=0; static int lim=0;
              if(!lim){ const char* e=std::getenv("D2_PUMPSTAT"); lim=(e&&*e)?std::atoi(e):12; }
              if(lines<lim){ ++lines;
                  jpline("pompe: appels=%u vides=%u livres=%u timer=%u paint=%u disp=%llu present=%u (5 s)",
                         pcAll, pcEmpty, pcDeliv, pcTimer, pcPaint, (unsigned long long)g_dispN,
                         ddraw_flip_count ? ddraw_flip_count() : 0u); } } }
        // MCI VIDEO. While an intro plays the guest sits HERE: its queue is
        // empty and it is waiting for MM_MCINOTIFY, so this pump is the only
        // clock the player has. Decode/present what is due, and when the last
        // frame is out, DELIVER the notification.
        //
        // The relay preserves eax: the stub saves the shim's result, calls the
        // guest's MCIWnd proc (stdcall -- it pops its own four arguments),
        // restores eax and returns to the caller. Without that, the proc's
        // return value would become PeekMessageA's, i.e. "a message is
        // available" with an unfilled MSG, and the guest would dispatch stale
        // data.
        if(avi_tick()){
            const uint32_t proc=avi_notify_proc();
            const uint32_t mh=avi_mci_hwnd();
            if(proc && !relay_proc_ok(proc)){ relay_refuse("avi-fin",proc,0x3B9,mh); }
            else if(proc){
                relay_note("avi-fin",proc,0x3B9,mh);
                uint32_t retaddr=c.read_u32(c.reg(R_ESP));
                const uint32_t st=misc(0x40);
                std::vector<uint8_t> b; b.reserve(32);
                auto P32=[&](uint8_t op,uint32_t v){ b.push_back(op); for(int i=0;i<4;i++) b.push_back((uint8_t)(v>>(8*i))); };
                b.push_back(0x50);                                    // push eax (keep the shim's result)
                P32(0x68,mh);                                         // lParam = the MCI window
                b.push_back(0x6A); b.push_back(0x01);                 // wParam = MCI_NOTIFY_SUCCESSFUL
                P32(0x68,0x3B9);                                      // MM_MCINOTIFY
                P32(0x68,mh);                                         // hwnd
                P32(0xB8,proc); b.push_back(0xFF); b.push_back(0xD0); // mov eax,proc ; call eax
                b.push_back(0x58);                                    // pop eax
                P32(0x68,retaddr); b.push_back(0xC3);                 // push retaddr ; ret
                c.write(st,b.data(),(uint32_t)b.size());
                br.redirect_next(st);
            }
        }
        // PHYSICAL CONTROLS: hooked to the PUMP, not to blits. They used to be
        // read only from the per-frame body, itself triggered by
        // BitBlt/StretchBlt. On a screen where D2 stops redrawing, the
        // controller was therefore never sampled at all and no click was
        // injected — which made the pause menu's "Save and exit" impossible
        // to click, even though the same buttons work fine on character
        // creation or the video options screens, which the game keeps
        // redrawing. Chain effect: without a clean exit, D2 never replaces
        // the 335-byte stub written at character creation with a real save,
        // and it's that stub whose reload breaks half the time.
        // The pump always runs (~4000 calls per frame), hence the ~60 Hz cap:
        // same useful rate as before, independent of rendering.
        // The remote command channel (D2CMDFILE) suffered EXACTLY the same
        // defect: read from the per-frame body, so frozen on static screens —
        // precisely the ones where remote control is needed.
        { static uint64_t lastIn=0; uint64_t nowIn=rt_now_us();
          if(nowIn-lastIn>=16000ull){ lastIn=nowIn;
              text_focus_poll(c);                     // publie le focus AVANT le tick d'entree
              if(d2vita_input_tick) d2vita_input_tick(&c);
              cmd_poll(); } }
        // A3: 5 s summary of the mouse moves (see g_mvDeliv above).
        { static uint64_t mvT0=0; const uint64_t nowU=rt_now_us(); if(!mvT0) mvT0=nowU;
          if(nowU-mvT0>=5000000ull){ mvT0=nowU;
                                jpline("pompe: souris WM_MOUSEMOVE livrees=%u dispatchees=%u refusees=%u invalidations=%u updatewin=%u iswindow=%u/%u paint=%u (5 s)",
                         g_mvDeliv, g_mvDisp, g_mvRefus, g_invN, g_updN, g_iswT, g_iswN, g_paintN);
                g_invN = 0; g_updN = 0; g_iswN = 0; g_iswT = 0; g_paintN = 0; } }
        // A timer the guest armed via SetTimer becomes a real WM_TIMER here; it
        // is queued (not returned directly) so it takes the same fillMsg path
        // as every other message. No-op for a guest that armed none.
        // ---- DRAIN GUARD (Age of Empires) -----------------------------------
        // EMPIRES' outer loop is a `while (PeekMessage(..., PM_REMOVE))` DRAIN:
        // it throws every message away and only leaves the loop when the queue
        // is EMPTY. A timer synthesized from inside the peek therefore makes
        // that loop unable to end, and the boot log says so exactly: 199 calls,
        // 197 delivered, 1 empty, 184 of them WM_TIMER -- and in 13 s not one
        // DispatchMessageA (g_dispN never moves) nor one wndproc entry (the
        // 0x03975xxx blocks: 9, all at 19-20 s). So the messages are consumed
        // and discarded, not processed.
        // A guest that never dispatches is not using its timers: after 64
        // timers with no dispatch at all, hold them back to ONE probe per
        // second so the queue really empties and the drain can end. Full rate
        // resumes the moment the guest dispatches anything.
        // Revert: delete this block and go back to the two-line timer push.
        static uint32_t dgTimers=0, dgDispAt=0, dgDumps=0;
        static bool dgSuspect=false, dgSaid=false; static uint64_t dgProbeAt=0;
        static bool dgArmed=false;      // P1: one empty answer before a timer goes out
        if(g_msgQ.empty() && aoe_timer_due){
            bool allow=true;
            if(dgSuspect){
                if(g_dispN!=(uint64_t)dgDispAt){ dgSuspect=false; dgTimers=0;
                    jpline("pompe: minuteur REPRIS — le guest traite enfin ses messages (disp=%llu)",
                           (unsigned long long)g_dispN); }
                else { const uint64_t nowU=rt_now_us();
                       allow=(nowU-dgProbeAt>=1000000ull); if(allow) dgProbeAt=nowU; }
            }
            if(allow){
                // P1: Windows synthesizes WM_TIMER only when the queue is empty,
                // and this guest's loop body (~70-100 ms) is far slower than the
                // 16 ms clamp, so pushing into this very peek means the drain at
                // 0x039749ab never ends (vides=1 in 84 s) and OnIdle
                // (0x039749ea, [edi+0xa8]) never runs. Answer "empty" first.
                if(!dgArmed){ dgArmed=true; }
                else { uint32_t th=0,tid=0;
                       if(aoe_timer_due(&th,&tid)){ g_msgQ.push_back({0x113u,tid,0u}); ++pcTimer; ++dgTimers; dgArmed=false; } }
            }
            if(!dgSuspect && dgTimers>=64 && g_dispN==(uint64_t)dgDispAt){ dgSuspect=true; dgProbeAt=rt_now_us();
                if(!dgSaid){ dgSaid=true;
                    jpline("pompe: minuteur SUSPENDU — %u WM_TIMER consecutifs sans un seul DispatchMessageA : le guest draine sa file au lieu de la traiter ; file laissee se vider (1 sonde/s) pour laisser sa boucle sortir",
                           dgTimers); } }
        }
        // ---- TARGETED DISASSEMBLY CHECK ------------------------------------
        // The guest's bytes are not in this workspace (no EMPIRES2.EXE), so the
        // loop at 0x039749ba can only be identified from the machine code that
        // actually runs. Two dumps, only once the drain is confirmed: the
        // caller's return address, the 64 bytes around it, and the first stack
        // slots of the frame. Decode offline with:
        //   objdump -D -b binary -m i386 --start-address=0x20
        if(dgSuspect && dgDumps<2){
            ++dgDumps;
            const uint32_t esp=c.reg(R_ESP), ret=c.read_u32(esp);
            jpline("pompe: DUMP #%u ret=0x%08x esp=0x%08x", dgDumps, ret, esp);
            for(int r=0;r<2;r++){
                char l[240]; int o=0; const uint32_t a=ret-0x20u+0x20u*(uint32_t)r;
                o+=snprintf(l+o,(size_t)(sizeof l-o),"pompe: code 0x%08x :", a);
                for(int i=0;i<32;i+=4) o+=snprintf(l+o,(size_t)(sizeof l-o)," %08x", c.read_u32(a+(uint32_t)i));
                jpline("%s", l);
            }
            { char l[240]; int o=0;
              o+=snprintf(l+o,(size_t)(sizeof l-o),"pompe: pile 0x%08x :", esp);
              for(int i=0;i<8;i++) o+=snprintf(l+o,(size_t)(sizeof l-o)," %08x", c.read_u32(esp+(uint32_t)(4*i)));
              jpline("%s", l); }
        }
        pump_drop_stale_click(g_msgQ);
        if(g_msgQ.empty()){ ++pcEmpty;
            // Real-clock mode: D2 paces frames by spinning on an empty pump
            // (~4000 peeks/frame measured) — each spin lap costs a trap plus a
            // scheduler round, which is what starved rendering on console.
            // Turn the spin into a 1 ms timed wait: other guest threads run,
            // and an all-blocked idle really sleeps.
            lw_peek_empty(c);   // D2_LOOPWATCH: bounds the render thread's wait
            // EMPIRES (g_guestRunexe): Windows PeekMessageA never blocks.
            // The 1 ms timed wait is for D2's spin pump (~4000 peeks/frame).
            // On Age of Empires each empty peek slept ~1.4 ms on the guest
            // core: the 2026-12-22 log shows 0.7-6.9 s of PeekMessageA per
            // 10 s (up to 65% of core 0) in menus and 1.4-3.6 s in game.
            // Its GetMessageA path already blocks properly when idle.
            // Revert: remove `&& !g_guestRunexe`.
            static bool nopw=getenv("D2_NOPUMPWAIT")!=nullptr;   // diag: isolate the peek-throttle
            if(g_realclock&&g_sched&&!nopw&&!g_guestRunexe){ static KEvent* nv=new KEvent(); nv->manual=true; nv->signaled=false;
                g_sched->wait_noresult(nv,1); }
            return 0u; }
        uint32_t mn=c.arg(2),mx=c.arg(3); GMsg m=g_msgQ.front();
        if((mn||mx) && (m.msg<mn||m.msg>mx)){              // filtered pump: not ours
            if(m.msg==0x200u) ++g_mvRefus;                 // A3: refused, stays queued
            return 0u; }
        fillMsg(c,c.arg(0),m);
        g_dmFillPm=c.arg(0);
        // DIAG (D2_TRACE_CLIC) : chaque message souris bouton livre au jeu, avec
        // la position que le jeu croit avoir (ses globals D2Client).
        { static int tr=-1; if(tr<0) tr=getenv("D2_TRACE_CLIC")?1:0;
          if(tr && (m.msg==0x201||m.msg==0x202||m.msg==0x204||m.msg==0x205) && (c.arg(4)&1)){
              uint32_t gx=g_d2base?c.read_u32(g_d2base+0x3a6ab0):0, gy=g_d2base?c.read_u32(g_d2base+0x3a6aac):0;
              uint32_t cx,cy; wx86_get_cursor(&cx,&cy);
              std::printf("  [clic] livre 0x%03x lParam=(%d,%d) curseur=(%u,%u) souris-jeu=(%u,%u) W=%u H=%u\n",
                  m.msg,(int)(int16_t)(m.lp&0xffff),(int)(int16_t)(m.lp>>16),cx,cy,gx,gy,
                  g_d2base?c.read_u32(g_d2base+0x31146c):0, g_d2base?c.read_u32(g_d2base+0x311470):0);
              std::fflush(stdout); } }
        if(c.arg(4)&1) g_msgQ.pop_front();               // PM_REMOVE
        if(m.msg==0x200u) ++g_mvDeliv;                    // A3: handed to the guest
        ++pcDeliv;
        if(m.msg==0x00fu) ++pcPaint;
        { static bool said=false; if(!said){ said=true;  // TEMP diag: first message ever delivered
              jpline("pompe: premier message livre msg=0x%03x wp=0x%08x lp=0x%08x",
                     m.msg, m.wp, m.lp); } }
        return 1u; });
    U("GetMessageA",4,[fillMsg](Cpu&c)->uint32_t{ g_gmN++;
        // Win32: GetMessage BLOCKS until a message exists; returning 0 means "a
        // WM_QUIT was dequeued", never "the queue happened to be empty".
        //
        // The empty->0 answer is what ended the 2026-12-09 EMPIRES run. Its pump
        // (0x039e73b0, MFC CWinThread::Run) is
        //     if (GetMessageA(&msg,...) == 0) return msg.wParam;
        // over the SAME MSG buffer DispatchMessageA was last handed, so the run
        // then left through _exit (0x03a3778e) -> doexit (0x03a3785f) ->
        // ExitProcess(6060=0x17ac). 0x17ac is the wParam of the WM_USER comm
        // message dispatched at 45.00 s
        // (AoE's "DP call failed" notification, see win32_shims_aoe.cpp DPLAYX),
        // NOT an exit code. The game's own quit path passes 0 (0x4ea9d5 `push 0`
        // in PostQuitMessage).
        //
        // So: an empty queue now does what Windows does -- synthesize an expired
        // WM_TIMER from the same source PeekMessageA uses, keep servicing the
        // port's host input poll/remote channel, and sleep 1 ms -- until a real
        // message (or a real WM_QUIT) arrives. A menu waiting for input sits
        // here by design, so this must not spin.
        // D2 keeps the old "empty means 0" answer: its pump was tuned against it
        // and is not the guest under investigation. The gate is g_guestRunexe,
        // NOT g_d2base: g_d2base is br.module_base(exe) and is therefore
        // non-zero for EMPIRES too -- gating on it made this whole block inert
        // (run of Dec 9 09:xx: still exited 6060, no `GetMessageA attend` line).
        // Revert: drop the for(;;) block and restore the two lines above it.
        const bool gmBlock = g_guestRunexe;
        static uint32_t gmWaits = 0;
        for(;;){
            if(aoe_mci_poll) aoe_mci_poll();      // end of a MIDI track -> MM_MCINOTIFY
            pump_drop_stale_click(g_msgQ);
            if(!g_msgQ.empty()) break;
            if(!gmBlock) return 0u;                      // legacy answer (D2)
            ++gmWaits;
            // PHYSICAL CONTROLS, before the timer push below. A due timer makes
            // this loop `continue` and return its message, so the tick used to be
            // skipped on exactly the iteration that ran: while the guest waits in
            // GetMessageA (EMPIRES' menu) the pad was read a few times a second.
            // Nothing about the pump's own behaviour changes: the tick is still
            // 16 ms gated and still runs on this thread.
            { static uint64_t lastIn=0; const uint64_t nowIn=rt_now_us();
              if(nowIn-lastIn>=16000ull){ lastIn=nowIn;
                  text_focus_poll(c);
                  if(d2vita_input_tick) d2vita_input_tick(&c);
                  cmd_poll(); } }
            if(aoe_timer_due){ uint32_t tw=0,tid=0;      // an armed timer is a message
                if(aoe_timer_due(&tw,&tid)){ g_msgQ.push_back({0x113u,tid,0u}); continue; } }
            lw_peek_empty(c);
            static bool gmnopw=getenv("D2_NOPUMPWAIT")!=nullptr;
            if(g_realclock&&g_sched&&!gmnopw){ static KEvent* nv=new KEvent(); nv->manual=true; nv->signaled=false;
                g_sched->wait_noresult(nv,1); }
            { static uint64_t t0=0; const uint64_t nowU=rt_now_us(); if(!t0) t0=nowU;
              if(nowU-t0>=5000000ull){ t0=nowU; static int lines=0; if(lines<6){ ++lines;
                  jpline("pompe: GetMessageA attend — file vide, %u attente(s) depuis le debut (le guest attend un message, comme sous Windows)", gmWaits); } } }
        }
        GMsg m=g_msgQ.front(); g_msgQ.pop_front(); fillMsg(c,c.arg(0),m); g_dmFillPm=c.arg(0);
        { static int tr=-1; if(tr<0) tr=getenv("D2_TRACE_CLIC")?1:0;   // DIAG, voir PeekMessageA
          if(tr && (m.msg==0x201||m.msg==0x202||m.msg==0x204||m.msg==0x205)){
              uint32_t gx=g_d2base?c.read_u32(g_d2base+0x3a6ab0):0, gy=g_d2base?c.read_u32(g_d2base+0x3a6aac):0;
              uint32_t cx,cy; wx86_get_cursor(&cx,&cy);
              std::printf("  [clic] GetMessage 0x%03x lParam=(%d,%d) curseur=(%u,%u) souris-jeu=(%u,%u) W=%u H=%u SHX=%d SHY=%d\n",
                  m.msg,(int)(int16_t)(m.lp&0xffff),(int)(int16_t)(m.lp>>16),cx,cy,gx,gy,
                  g_d2base?c.read_u32(g_d2base+0x31146c):0, g_d2base?c.read_u32(g_d2base+0x311470):0,
                  g_d2base?(int)c.read_u32(g_d2base+0x3a2858):0, g_d2base?(int)c.read_u32(g_d2base+0x3a285c):0);
              std::fflush(stdout); } }
        return m.msg==0x12?0u:1u; });
    U("DispatchMessageA",1,[&br](Cpu&c)->uint32_t{ g_dispN++;
        // ---- TEMPS : pourquoi un dispatch compte ne joint jamais le wndproc --
        // g_dispN++ est AVANT les deux sorties anticipees, donc « message jete »
        // et « wndproc execute » sont indiscernables dans la ligne pompe:, et
        // relay_note est muet dans les deux cas. Run 43-67 s : g_dispN suivait
        // exactement livres (97/97, 197/197, 273/273, 382/382) alors qu'aucune
        // ligne relay n'apparaissait et qu'aucun PROLOG de stub 0x0420xxxx ne
        // suivait 28 s -- les 382 dispatches sont donc tous sortis ici. pm,
        // g_wndProc, le MSG et les octets de la pompe separent les causes.
        // Revert: supprimer dm*, g_dmFillPm et les blocs marques TEMPS ; les
        // retours restent les memes, dans le meme ordre.
        static uint32_t dmCalls=0, dmNoMsg=0, dmNoProc=0, dmRelay=0; static uint64_t dmT0=0;
        uint32_t pm=c.arg(0);
        ++dmCalls;
        if(dmCalls<=3){
            const uint32_t esp=c.reg(R_ESP), ret0=c.read_u32(esp);
            char l[320]; size_t o=0;
            o+=(size_t)std::snprintf(l+o,sizeof l-o,"pompe: DispatchMessageA #%u pm=0x%08x wndproc=0x%08x esp=0x%08x ret=0x%08x pile:",
                                     dmCalls,pm,g_wndProc,esp,ret0);
            for(int i=0;i<5;i++) o+=(size_t)std::snprintf(l+o,sizeof l-o," %08x",c.read_u32(esp+4u*(uint32_t)i));
            jpline("%s",l);
            if(pm){ char l2[240]; size_t o2=0;
                o2+=(size_t)std::snprintf(l2+o2,sizeof l2-o2,"pompe: DispatchMessageA MSG 0x%08x (%s) hwnd=0x%08x msg=0x%03x wp=0x%08x lp=0x%08x t=%u",
                                          pm,c.hostptr(pm,0x1Cu)?"lisible":"HORS",c.read_u32(pm),c.read_u32(pm+4u),
                                          c.read_u32(pm+8u),c.read_u32(pm+12u),c.read_u32(pm+0x10u));
                jpline("%s",l2); }
            else jpline("pompe: DispatchMessageA pm NUL : le guest passe 0 ; dernier MSG rempli par Peek/GetMessage=0x%08x",g_dmFillPm);
            { const uint32_t a=ret0>=0x20u?ret0-0x20u:0u;   // les octets de la pompe elle-meme
              for(int r=0;r<2;r++){ char l3[240]; size_t o3=0; const uint32_t base=a+0x20u*(uint32_t)r;
                o3+=(size_t)std::snprintf(l3+o3,sizeof l3-o3,"pompe: code pompe 0x%08x :",base);
                for(int i=0;i<32;i+=4) o3+=(size_t)std::snprintf(l3+o3,sizeof l3-o3," %08x",c.read_u32(base+(uint32_t)i));
                jpline("%s",l3); } }
        }
        if(!pm) ++dmNoMsg; else if(!g_wndProc) ++dmNoProc; else ++dmRelay;
        { const uint64_t nowU=rt_now_us(); if(!dmT0) dmT0=nowU;
          if(nowU-dmT0>=5000000ull){ dmT0=nowU; static int lines=0; if(lines<12){ ++lines;
              jpline("pompe: dispatch=%u sans-MSG=%u sans-wndproc=%u relayes=%u (5 s)",
                     dmCalls,dmNoMsg,dmNoProc,dmRelay); } } }
        // ---- fin TEMPS ------------------------------------------------------
        if(!pm) return 0u;
        if(!g_wndProc) return 0u;
        uint32_t hwnd=c.read_u32(pm),msg=c.read_u32(pm+4),wp=c.read_u32(pm+8),lp=c.read_u32(pm+12);
        // Always visible: the win: relay line below is capped and may drop it.
        if(msg==0x3b9u) jpline("musique: MM_MCINOTIFY dispatche au jeu wp=%u lp=%u hwnd=0x%08x", wp, lp, hwnd);
        // DIAG pause (2026-12-21): WM_USER (0x400) = the game's own pause /
        // resume notices; activation / focus messages = the other possible
        // source of a "Game Paused" that never clears. First 60 of each.
        if(msg==0x400u){ static int nd=0; if(nd<60){ ++nd;
            jpline("win: dispatch WM_USER wp=0x%08x lp=0x%08x (#%d)", wp, lp, nd); }
            // DIAG pause (2026-12-21): the pause / resume command of the game
            // The pause text label is [GameScreen+0x11a8] with GameScreen =
            // [app+0x149c] (static 2026-12-21: show 0x4dc7d0, hide 0x4dc820,
            // driven by the message dispatcher 0x5bbe86 for 0x17a2 / 0x17a3).
            // Its visible gate is [label+0x6c]. Print all of it at the message.
            if(g_d2base && (wp==0x17a2u || wp==0x17a3u)){
                uint32_t app=0, gs=0, lab=0, lvt=0, vis=0xffffffffu;
                if(c.hostptr(g_d2base+0x2645c4u,4)) app=c.read_u32(g_d2base+0x2645c4u);
                if(app && c.hostptr(app+0x149cu,4)){ gs=c.read_u32(app+0x149cu);
                    if(gs && c.hostptr(gs+0x11a8u,4)){ lab=c.read_u32(gs+0x11a8u);
                        if(lab && c.hostptr(lab,4)){ lvt=c.read_u32(lab);
                            if(c.hostptr(lab+0x6cu,4)) vis=c.read_u32(lab+0x6cu); } } }
                jpline("win: WM_USER wp=0x%x app=0x%08x gs=0x%08x pause_label=0x%08x lvt=0x%08x vis=0x%08x",
                       wp, app, gs, lab, lvt, vis);
            } }
        // DIAG survol (2026-12-21): WM_MOUSEMOVE / WM_LBUTTONDOWN and the
        // screen object that handles messages first in 0x41fac0 ([0x66ea48+0x10],
        // getter 0x9f620). 10 lines per message, then mute.
        else if(msg==0x200u || msg==0x201u || msg==0x202u){
            static int nm=0, nc=0;
            int& pn = (msg==0x200u) ? nm : nc;
            if(pn < 10){ ++pn; uint32_t act=0;
                if(g_d2base && c.hostptr(g_d2base+0x26ea58u,4)) act=c.read_u32(g_d2base+0x26ea58u);
                jpline("survol: dispatch msg=0x%03x wp=0x%08x lp=0x%08x actif=0x%08x", msg, wp, lp, act); } }
        else if(msg==0x0Fu){
            // DIAG (2026-12-22): a WM_PAINT reaches the wndproc through the pump.
            // 12 lines: the proof that the guest repaints in game without the
            // re-entrant UpdateWindow dispatch that crashed build 22.
            static int npt=0; if(npt<12){ ++npt; uint32_t act=0;
                if(g_d2base && c.hostptr(g_d2base+0x26ea58u,4)) act=c.read_u32(g_d2base+0x26ea58u);
                jpline("pompe: WM_PAINT dispatche hwnd=0x%08x actif=0x%08x (#%d)", hwnd, act, npt); } }
        else if(msg==0x1Cu || msg==0x06u || msg==0x07u || msg==0x08u || msg==0x86u || msg==0x10u || msg==0x111u || msg==0x112u){
            static int na=0; if(na<60){ ++na;
                jpline("win: dispatch msg=0x%03x wp=0x%08x lp=0x%08x (#%d)", msg, wp, lp, na); } }
        // Keyboard input belongs to the FOCUSED window, and that is a
        // system-class child here (the edit box of the New Player screen), not
        // the game's main window. Feed the control model and stop: passing
        // these to the main proc is what made typing reach nothing.
        // Is the port's on-screen keyboard still OPEN? The guest NEVER takes the
        // focus off its name box (the 2026-12-11 note on kb_edit_draw), so the
        // focus alone cannot say whether that box -- and the guest object behind
        // it -- still exists. The 2026-12-13 18:59 log shows what happens
        // without this gate: at 47 s the panel closed (`edit: boite retiree`),
        // and at 218 s, in game, Square still relayed WM_KEYDOWN to 0x042010e0
        // whose GWL_USERDATA object 0x07c316a8 had been reused
        // (+0x40=0x40e00000, +0xf4=0xffff); the subclassed proc called
        // [eax+0x48] through it and the console died at eip=1.
        //
        // It must NOT clear g_childFocus: the input tick opens the keyboard from
        // exactly this value (wx86_child_focus, vita_present.cpp), so clearing it
        // stopped the panel from EVER opening -- the 2026-12-13 19:45 log:
        // `edit: focus enfant 0x042010e0 abandonne (clavier ferme)` one tick
        // after the box was created, then "clicking the name field brings no
        // keyboard". Only the RELAY is suspended; the focus stays, so the panel
        // opens on the next tick and the relay works again while it is open.
        // Revert: delete the two lines that compute edit_relay_ok.
        // ENTER closes the panel in the SAME tick that it queues its key
        // (vita_present.cpp press(): ACT_ENTER emits VK_RETURN, then asks for
        // the close). With the open/closed test alone the relay therefore went
        // away before the guest dispatched the key: the 2026-12-13 20:06 log
        // has `clavier: fermeture demandee` at 57 s and NO `0x100 wp=0x0d`
        // relay, then the game read 4 characters. D2_EDITRELAY_GRACE ms
        // (default 400) of relay after the panel closes keep that key, and the
        // 170 s tail that caused the crash stays closed.
        static int64_t graceMs = -1;
        if (graceMs < 0) { const char* e = getenv("D2_EDITRELAY_GRACE");
            graceMs = e ? (int64_t)atoi(e) : 400; if (graceMs < 0) graceMs = 0; }
        static uint64_t closedAt = 0;
        const bool panelOpen = !wx86_edit_open || wx86_edit_open() != 0;
        if (panelOpen) closedAt = 0;
        else if (!closedAt) closedAt = rt_now_us();
        const bool inGrace = closedAt && rt_now_us() - closedAt <= (uint64_t)graceMs * 1000ull;
        const bool edit_relay_ok = g_childFocus && (panelOpen || inGrace);
        if(g_childFocus && !edit_relay_ok){
            static int nz=0; if(nz<2){ ++nz; char m[144];
                std::snprintf(m,sizeof m,"edit: relais suspendu (clavier ferme) hwnd=0x%08x", g_childFocus);
                d2vita_progress(m); }
        }
        if(g_childFocus && edit_relay_ok){
            const uint32_t ch=g_childFocus;
            // The field is a real EDIT control that the guest SUBCLASSED. Its
            // proc filters each char (FUN_004ed200), tracks the caret with
            // EM_GETSEL and turns WM_KEYDOWN VK_RETURN into OK (vtable+0xb4).
            // Writing only into our own model skipped all of that: the name
            // reached GetWindowTextA, and Return did nothing. Relay the message
            // to that proc; the EDIT class behind CallWindowProcA answers.
            if(msg==0x102u || msg==0x100u){
                const uint32_t proc=child_wndproc(ch);
                if(proc && relay_proc_ok(proc)){
                    static int nrel=0;
                    if(nrel<48){ ++nrel; char m[200];
                        std::snprintf(m,sizeof m,
                            "edit: relais hwnd=0x%08x msg=0x%03x wp=0x%08x lp=0x%08x -> proc=0x%08x%s",
                            ch,msg,wp,lp,proc,nrel==48?" (suite muette)":"");
                        d2vita_progress(m); }
                    // State probe (bounded 8 lines): the AOE crash of
                    // 2026-12-13 died in the child proc at 0x4ecec5
                    // `call [eax+0x48]` with eax = [[objet+0x40]] = 0, so the
                    // next run must say whether +0x40 is already wrong BEFORE
                    // the relay (guest object damage) or only afterwards.
                    if(nrel<=8){
                        const uint32_t ud=win_long_get(ch,-21);
                        char s2[200];
                        std::snprintf(s2,sizeof s2,
                            "edit: etat obj=0x%08x +0xf4=0x%08x +0x40=0x%08x +0x6c=0x%08x +0x70=0x%08x +0x104=0x%08x",
                            ud, ud?c.read_u32(ud+0xf4u):0u, ud?c.read_u32(ud+0x40u):0u,
                            ud?c.read_u32(ud+0x6cu):0u, ud?c.read_u32(ud+0x70u):0u,
                            ud?c.read_u32(ud+0x104u):0u);
                        d2vita_progress(s2);
                    }
                    const uint32_t retaddr=c.read_u32(c.reg(R_ESP));
                    br.redirect_next(guest_call_stub(c,proc,ch,msg,wp,lp,retaddr));
                    return 0u;
                }
                // No guest subclass on this handle: the port's own edit model.
                child_edit_msg(c,"clavier",ch,msg,wp,lp);
                static bool said=false; if(!said){ said=true;
                    jpline("edit: clavier dirige vers l'enfant 0x%08x (saisie du nom)",ch); }
                return 0u;
            }
            if(msg==0x101u) return 0u;                                 // WM_KEYUP
        }
        if(msg==0x200u) ++g_mvDisp;                       // A3: the guest kept it
        if(!relay_proc_ok(g_wndProc)){ relay_refuse("DispatchMessageA",g_wndProc,msg,hwnd); return 0u; }
        relay_note("DispatchMessageA",g_wndProc,msg,hwnd);
        // Hand the wndproc ecx = D2's message-handler global [Game.exe+0x37d55d8]
        // so its `cmp ecx,[that]; je` terminates the hook chain (default proc)
        // instead of call'ing an uninitialized/garbage handler pointer.
        if(g_d2base) g_wndCallEcx=c.read_u32(g_d2base+0x3d55d8);
        uint32_t retaddr=c.read_u32(c.reg(R_ESP));
        // guest stub: wndproc(hwnd,msg,wp,lp); return to call site (eax = wndproc
        // result). Data-driven round-robin slots — see guest_call_stub (SMC-safe
        // for the dynarec backend; a preemption mid-stub must not see its data
        // rewritten by the next dispatch, hence 8 slots).
        br.redirect_next(guest_call_stub(c,g_wndProc,hwnd,msg,wp,lp,retaddr));
        return 0u; });
    // Key state mirrors the injected input: D2Win widgets confirm mouse-button
    // presses via GetKeyState(VK_LBUTTON), not just the window message.
    U("GetKeyState",1,[](Cpu&c)->uint32_t{ return (g_keyState[c.arg(0)&0xff]&0x80)?0xFFFF8000u:0u; });
    // GetAsyncKeyState must answer the way the real call does: bit 0 = "down
    // now", bit 15 = "pressed since the previous query". This returned
    // 0xFFFF8000 for a held key, so bit 0 was ALWAYS clear and a caller testing
    // `& 1` never saw the button. The one-shot 0x8000 for a key that went up
    // since the last query is the other half of the real contract; without it
    // a poller that waits for the release edge waits forever.
    //
    // 2026-12-13, Ghidra, DISPROVED: "EMPIRES reads its buttons this way" is
    // wrong. EMPIRES has exactly three GetAsyncKeyState references and only two
    // real calls, both in FUN_004b2e00 (guest 0x03a4b2e00 = Ghidra RVA
    // 0x4b2e00), which is the EDGE-SCROLL routine: it scrolls while the cursor
    // sits in the window's border band and does `if (GetAsyncKeyState(1) < 0 ||
    // GetAsyncKeyState(2) < 0) goto done` -- a held button only CANCELS the
    // scroll. No click and no selection can come from this call. Its three
    // GetKeyState calls are the CTRL/ALT/SHIFT modifiers of the message thunks
    // (globals 0x7ddfa0 / 0x7ddf98 / 0x7ddf6c); the button state that matters
    // for selection arrives as WM_LBUTTONDOWN through the window proc chain.
    U("GetAsyncKeyState",1,[](Cpu&c)->uint32_t{
        const uint32_t vk=c.arg(0)&0xffu;
        static uint8_t wasDown[256] = {0};
        const bool down = (g_keyState[vk]&0x80)!=0;
        uint32_t r = 0;
        if (down) r = 0xFFFF8001u;                       // down now (+ sign bit)
        else if (wasDown[vk]) r = 0xFFFF8000u;           // released since last query
        wasDown[vk] = down ? 1u : 0u;
        // TEMP diag (one line per 10 s, left button only): is the guest ASKING
        // for the left button, and does it see it down? EMPIRES' window proc
        // has no 0x201/0x202 case, so this call from its 33 ms service is the
        // only way a click can reach the game. Zero calls here means no click
        // can be seen, whatever the pump delivers. Delete with the counter.
        if (vk == 1u) { static uint32_t n = 0, nd = 0, nr = 0; static uint64_t t0 = 0;
            ++n; if (down) ++nd; else if (r) ++nr;
            const uint64_t now = rt_now_us(); if (!t0) t0 = now;
            if (now - t0 >= 10000000ull) { t0 = now;
                jpline("souris: GetAsyncKeyState(gauche) appels=%u bas=%u relache=%u (10 s)", n, nd, nr);
                n = nd = nr = 0; } }
        return r; });
    U("GetKeyboardState",1,[](Cpu&c){
        // DIAG scroll (2026-12-21): who asks for the keyboard, and do the four
        // arrow keys (VK 0x25..0x28) ever show as down in the buffer? One line
        // per 10 s; the one that never moves says which side is silent.
        static uint32_t nc=0, na=0; static uint64_t t0=0;
        ++nc;
        if((g_keyState[0x25]&0x80)||(g_keyState[0x27]&0x80)||(g_keyState[0x26]&0x80)||(g_keyState[0x28]&0x80)) ++na;
        { const uint64_t now=rt_now_us(); if(!t0) t0=now;
          if(now-t0>=10000000ull){ t0=now; char m[128];
            std::snprintf(m,sizeof m,"clavier: GetKeyboardState appels=%u fleches=%u (10 s)",nc,na);
            d2vita_progress(m); nc=na=0; } }
        c.write(c.arg(0),g_keyState,256); return 1u; });
}
