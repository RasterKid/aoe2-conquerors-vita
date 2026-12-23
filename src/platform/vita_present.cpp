// src/platform/vita_present.cpp — Vita-only. See vita_present.h.
#ifdef __vita__
#include "runtime/gil.h"
#include <malloc.h>
#include "runtime/trapcnt.h"
#include <utility>   // trap counts per slot: the denominator for the "traversals" cost line
#ifdef D2_TLSWRAP
// Counter defined in rt_boot.cpp (measurement build D2VPK_TLSWRAP=1). Must be
// declared at FILE scope: an extern "C" linkage spec is not allowed inside a
// function body.
extern "C" unsigned d2_emutls_calls;
extern "C" int d2_tlswrap_dump(char*, unsigned);
#endif
#include "platform/vita_present.h"
#include "platform/vita_net.h"
#include "platform/vita_kb.h"   // full virtual keyboard (layouts, font, drawing)
#include "platform/radial_menu.h"   // 7-sector radial menu (hold Select + left stick)
#include "platform/pad_core.h"      // aim assist: pure core
#include "platform/pad_sampler.h"   // every pad/touch sample between two ticks (low fps)
#include "platform/controls_scan.h" // controls.txt button names (shared with padst::on)
#include "runtime/pad_state.h"      // per-frame guest snapshot (hooks)
#include "runtime/win32_shims_window.h"   // P8: wx86_get_hcursor / wx86_get_cursor
#include "platform/controls_help.h"   // title-screen controls-help icon/panel
#include "platform/item_assist.h"     // item assist: ground labels + D-pad browse + Cross pick-up
#include "runtime/text_focus_probe.h"   // d2vita_text_focus : edit box focalisee (ouverture auto du clavier)
#include "platform/vita_gxm.h"      // d2gxm_ui_active: le menu part-il sur le GPU ?
#include "platform/vita_host.h"        // engine: log, cores, sleep (CONSOLE-specific)
#include "runtime/host_clock.h"           // engine: monotonic host clock
#include "runtime/scripted_input.h"       // inj_set_bounds : le curseur injecte suit la taille du jeu
#include "runtime/cpu.h"                  // d2rt::Cpu — screen-state reads (controls_help)
#include "runtime/screen_state.h"         // d2_title_screen_active(cpu)
#include "platform/present_scale.h"   // engine: generic scaling (D2_PRESENT_WX86)
#include "crashreport/build_id.h"     // d2cr::build_id() : etiquette de build a l'ecran

#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <string>
#include <psp2/display.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>    // D2_SCHEDPROBE probe (kernel threads)
#include <psp2/kernel/cpu.h>          // SCE_KERNEL_CPU_MASK_USER_n (D2_COEURS)
#include <psp2/power.h>
#include <psp2/rtc.h>
#include <psp2/io/stat.h>
#include <psp2/io/fcntl.h>
#include <psp2/apputil.h>
#include <psp2/system_param.h>
#include <psp2/sysmodule.h>
#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <cmath>
#include <strings.h>
#include <pthread.h>   // v5 probe: reproduces the heartbeat's pte code path

// VitaSDK runtime sizing. rt_boot's main() has a very large frame (hundreds of
// shim lambdas) and loads ~40 MiB of DLL images onto the C++ heap via slurp()
// + PeImage — the default main-thread stack and newlib heap are far too small,
// which crashes the boot silently at a fixed point. The dynarec arena is a
// separate memblock, so this heap is only for C++/STL + module bytes.
extern "C" {
unsigned int sceUserMainThreadStackSize = 4 * 1024 * 1024;    // 4 MiB host stack
// 46 MiB newlib heap. The heap is reserved as one fixed block at boot: this
// ceiling is hard regardless of how much system RAM is actually free, and
// std::bad_alloc hits it even with plenty of system memory left. (The JIT
// code cache no longer draws from it: it has its own VM segments, see
// mman_vita.c.) 38 MiB was a few MiB above the peak observed at the time
// (~30.6 MiB); a 75-minute field session on 0.1.11-beta5 ended at
// `en-cours=31895 Ko ... libre=624 Ko` (the RegionAlloc maps grow with the
// guest's allocation count), so 2026-09-24 raised it to 46 MiB out of the
// 32 MiB the arena shrink returned to the user partition. Total user
// budget: arena (259 MiB, D2ARENA in d2_boot_config.cpp) + 46 MiB heap +
// 4 MiB stack + 2 x 16 MiB JIT segments = 341 MiB, within the
// extended-memory app mode budget (param.sfo ATTRIBUTE2, set in
// build_rt_boot_vpk.sh; ~355 MiB seen free at boot on console).
//
// 2026-12-22: 46 -> 40 MiB. The 2026-12-22 AoE run used at most 16848 KiB of
// this heap while the JIT pool stayed stuck at 16 MiB (second segment refused,
// sce=0x80024b0b, with free user 39936 KiB) and eviction waves stalled frames
// up to 1.4 s. The 6 MiB returned to the user partition give the next JIT
// segment request room to land (the ladder 16/8/4/2/1 MiB is tried), while
// 40 MiB keeps ~23 MiB above the observed AoE peak and ~8 MiB above the
// 31.9 MiB D2 peak (0.1.11-beta5, 75 min).
unsigned int _newlib_heap_size_user     = 40 * 1024 * 1024;
}

// D2VITA_PROGRESS_PATH is defined in platform/vita_present.h (shared by
// multiple translation units).

// ===========================================================================
//  CONSOLE SERVICES — now live in the engine
// ===========================================================================
// The durable progress log, the monotonic clock, and core assignment are
// CONSOLE-specific, not game-specific: the engine targets the Vita, so they
// belong to it and live in winx86 platform/vita_host.{h,cpp}.
//
// The only port-specific data left is the PATH above: each port writes to
// its own folder. It's published to the engine via a CONSTANT-initializer
// definition — not a setter called at startup — because a progress-log line
// can be emitted before any initialization point, and a lazy initializer
// would pull in __cxa_guard_acquire, exactly the trap family tools/build_vpk.sh's
// `nm` guard exists to catch.
extern "C" const char* const wx86_vita_progress_path = D2VITA_PROGRESS_PATH;

// Thin aliases: about fifty call sites in this repo use the d2vita_* names,
// so a mass rename has no place in an ownership move and would only get lost
// in the noise. A port only needs to supply the log PATH; everything else
// forwards straight to the engine's own wx86_vita_* symbols.
// The panel is the same stream as the file: a milestone that is worth writing
// down is worth showing, and duplicating the call sites would let the two
// drift. d2vita_bootline is declared by the header and is a no-op off target.
void d2vita_progress(const char* msg) { wx86_vita_progress(msg); d2vita_bootline(msg); }

// The monotonic clock lives in runtime/host_clock.h rather than vita_host:
// it's meaningful outside the console context too.
uint64_t d2vita_now_ms() { return wx86_now_ms(); }
uint64_t d2vita_now_us() { return wx86_now_us(); }
void d2vita_sleep_ms(uint32_t ms) { wx86_vita_sleep_ms(ms); }

int  d2vita_core_mask(int who) { return wx86_vita_core_mask(who); }
void d2vita_core_register(const char* nom, int uid, unsigned wanted, int pin_rc) {
    wx86_vita_core_register(nom, uid, wanted, pin_rc); }
extern "C" int  d2vita_pin_self(int mask, unsigned* relu) { return wx86_vita_pin_self(mask, relu); }

// WinHelpA notice (see win32_shims_aoe.cpp): the PC help file opens in the
// Windows Help viewer, which the Vita does not have, so the game's own Help
// Dialog showed a blank tile. A short notice is drawn over the frame instead.
static volatile int g_helpTtl = 0;   // presented frames left to show it
extern "C" void d2vita_help_notice(void) { g_helpTtl = 240; }

namespace {
constexpr int SCR_W = 960, SCR_H = 544;
int g_game_w = 800, g_game_h = 600;    // last presented GAME resolution (input layer maps to it)
// Called from the GLIDE path (d2gxm_set_window): without it, input stays
// stuck at 800x600 when the game changes resolution under Glide (touch taps
// land in the wrong place).
extern "C" void d2vita_set_game_size(int w, int h) {
    if (w <= 0 || h <= 0) return;
    if (w == g_game_w && h == g_game_h) return;
    g_game_w = w; g_game_h = h; inj_set_bounds(w, h);
    char m[72]; std::snprintf(m, sizeof m, "entree: resolution du jeu -> %dx%d (Glide)", w, h);
    d2vita_progress(m);
}
// Projection écran <- fenêtre de jeu, publiée par le chemin GXM (proj_update).
// Sans elle, l'entrée supposerait que l'image remplit l'écran : dès qu'il y a
// des bandes (D2_ASPECT=4:3), le curseur tactile atterrirait décalé.
// Tant qu'elle n'a pas été publiée (chemin GDI, GXM non armé), on garde
// EXACTEMENT l'ancienne formule.
bool  g_map_ok = false;
float g_map_ox = 0.f, g_map_oy = 0.f, g_map_ix = 1.f, g_map_iy = 1.f;
// Même knob que le chemin GXM (D2_ASPECT), relu ici : les deux chemins de
// présentation sont indépendants et mutuellement exclusifs.
bool aspect_iso() {
    static int v = -1;
    if (v < 0) { const char* a = getenv("D2_ASPECT");
        v = (a && (!std::strcmp(a, "etire") || !std::strcmp(a, "stretch") ||
                   !std::strcmp(a, "0"))) ? 0 : 1; }
    return v != 0;
}
extern "C" void d2vita_set_present_map(float ox, float oy, float ix, float iy) {
    if (ix <= 0.f || iy <= 0.f) return;
    g_map_ox = ox; g_map_oy = oy; g_map_ix = ix; g_map_iy = iy; g_map_ok = true;
}
// Pavé tactile avant (1920x1088) -> espace fenêtre de jeu.
// Sans carte publiée : l'ancienne formule entière, inchangée. Avec : on passe
// par l'écran pour pouvoir retirer les bandes (et on perd au passage la double
// troncature entière de l'ancienne, ce qui ne peut que rapprocher du bon
// pixel).
inline void pad_to_game(int px, int py, int* gx, int* gy) {
    if (!g_map_ok) { *gx = px * g_game_w / 1920; *gy = py * g_game_h / 1088; return; }
    const float sx = (float)px * (float)SCR_W / 1920.f;
    const float sy = (float)py * (float)SCR_H / 1088.f;
    *gx = (int)((sx - g_map_ox) * g_map_ix);
    *gy = (int)((sy - g_map_oy) * g_map_iy);
}
// The inverse: where a GAME coordinate lands on the 960x544 panel.
inline void game_to_screen(int gx, int gy, int* sx, int* sy) {
    if (!g_map_ok) { const int gw = g_game_w > 0 ? g_game_w : 800, gh = g_game_h > 0 ? g_game_h : 600;
                     *sx = gx * SCR_W / gw; *sy = gy * SCR_H / gh; return; }
    *sx = (int)((float)gx / g_map_ix + g_map_ox);
    *sy = (int)((float)gy / g_map_iy + g_map_oy);
}
uint32_t* g_fb[2] = {nullptr, nullptr};
SceUID    g_fb_uid[2] = {0, 0};
int       g_cur = 0;
bool      g_inited = false;
// P8/P9: pad_state is written only by Diablo II's frame hook (pad_state.cpp:69-73).
// g_d2base cannot serve as the discriminator (rt_boot.cpp:2984 sets it for whatever
// guest loaded, i.e. 0x00400000 for EMPIRES2.EXE) and g_114 is a hardcoded const true.
bool      g_padst_seen = false;

// --- FPS overlay (top-left). Real GAME frames: d2vita_present runs once per
// guest frame, so a rolling average over the present calls IS the game fps.
// Drawn straight into the framebuffer with a tiny 8x8 digit font at 3x scale.
// Off by default; D2VITA_FPS=1 to show.
const uint8_t g_digits[10][8] = {
    {0x3C,0x66,0x6E,0x76,0x66,0x66,0x3C,0},{0x18,0x38,0x18,0x18,0x18,0x18,0x7E,0},
    {0x3C,0x66,0x06,0x0C,0x18,0x30,0x7E,0},{0x3C,0x66,0x06,0x1C,0x06,0x66,0x3C,0},
    {0x0C,0x1C,0x3C,0x6C,0x7E,0x0C,0x0C,0},{0x7E,0x60,0x7C,0x06,0x06,0x66,0x3C,0},
    {0x1C,0x30,0x60,0x7C,0x66,0x66,0x3C,0},{0x7E,0x06,0x0C,0x18,0x30,0x30,0x30,0},
    {0x3C,0x66,0x66,0x3C,0x66,0x66,0x3C,0},{0x3C,0x66,0x66,0x3E,0x06,0x0C,0x38,0},
};
void draw_fps(uint32_t* fb, int fps10) {           // fps*10 (one decimal)
    if (fps10 < 0) fps10 = 0; if (fps10 > 999) fps10 = 999;   // "99.9" max => txt always fits
    char txt[8]; int n = std::snprintf(txt, sizeof txt, "%d.%d", fps10/10, fps10%10);
    const int S = 3, X0 = 8, Y0 = 8;               // 3x scale, top-left corner
    int wpx = n*8*S + 8, hpx = 8*S + 8;            // black backing box
    for (int y = 0; y < hpx; ++y)
        for (int x = 0; x < wpx; ++x)
            fb[(size_t)(Y0-4+y)*SCR_W + (X0-4+x)] = 0xFF000000u;
    for (int i = 0; i < n; ++i) {
        const uint8_t* g;
        if (txt[i] >= '0' && txt[i] <= '9') g = g_digits[txt[i]-'0'];
        else if (txt[i] == '.') { static const uint8_t dot[8]={0,0,0,0,0,0,0x18,0x18}; g = dot; }
        else continue;
        for (int gy = 0; gy < 8; ++gy)
            for (int gx = 0; gx < 8; ++gx)
                if (g[gy] & (0x80 >> gx))
                    for (int sy = 0; sy < S; ++sy)
                        for (int sx = 0; sx < S; ++sx)
                            fb[(size_t)(Y0+gy*S+sy)*SCR_W + (X0+i*8*S+gx*S+sx)] = 0xFFFFFFFFu;
    }
}
// --- Full virtual keyboard (drawn into the frame buffer) --------------------
// Opened/closed by R+Start at any time. The LAYOUT, font, drawing, and state
// machine live in src/platform/vita_kb.h — a self-contained header, no
// VitaSDK, so it's testable on the host (tools/tests/kb_test.cpp covers all
// 95 printable ASCII characters, drawing bounds, touch, and masking).
// Only the wiring lives here: buttons -> state, actions -> d2vita_inject.
// Written by the input tick (game thread), drawn by the presentation thread:
// volatile state, a benign race (display only).
// D2_KBSIMPLE=1 restores the earlier, simpler layout without a rebuild.
d2kb::State g_kb;
int g_kb_simple = -1;                 // read once, on first open
radial_menu::State g_rm{};            // radial menu: state written by the input tick, read by presentation
// Aim/item overlay (game coords): diamond on the aim target, cyan brackets
// on the item-assist focus. Published when it changes by the input
// thread; consumed by draw_reticle on the GXM DISPLAY thread (see
// display_cb in vita_gxm.cpp — runs on sceGxm's display thread, not the
// game thread). A seqlock avoids tearing the read across the writer's
// several stores (a fresh `has` paired with a stale x/y from the previous
// target/item showed up on console as an intermittent, sometimes-large
// jump of the loot cursor).
struct OverlayPub { int retHas, retVer, retX, retY, lootHas, lootX, lootY, lootW, lootH; };
static volatile unsigned g_ovSeq = 0;
static OverlayPub g_ovPub = {};
static void overlay_publish(const OverlayPub& p) {
    g_ovSeq = g_ovSeq + 1;                          // odd: write in progress
    __sync_synchronize();
    g_ovPub = p;
    __sync_synchronize();
    g_ovSeq = g_ovSeq + 1;                          // even: stable
}
static OverlayPub overlay_read() {
    OverlayPub p{}; unsigned s0, s1;
    do {
        s0 = g_ovSeq;
        __sync_synchronize();
        p = g_ovPub;
        __sync_synchronize();
        s1 = g_ovSeq;
    } while ((s0 & 1u) || s0 != s1);
    return p;
}
uint32_t g_kb_last_focus = 0;         // ouverture auto du clavier : dernier focus texte vu
// Edit child of the current keyboard session (set by kb_open_now). Only this
// child's name box may be drawn: the old Campaign child kept "qq" and was
// redrawn over the Save Game screen (15:45 and 16:06 logs).
static uint32_t g_kb_edit_hwnd = 0;
// Title-screen controls-help icon/panel (src/platform/controls_help.h):
// same benign-race model as g_kb/g_rm above — written by the input tick,
// drawn by the presentation path. Declared here, alongside g_kb/g_rm,
// rather than near g_ctl_prev further down (where the plan draft originally
// placed it): d2vita_overlay() and the GDI presentation function both draw
// this overlay and are defined ABOVE the anonymous namespace that holds
// g_ctl_prev/g_btn[], so declaring it there would leave those two draw
// sites referencing it before its declaration.
ced::State g_ch;
bool d2ch_title_active_cached = false;   // recomputed every ~4 ticks by
                                          // d2vita_input_tick; read by that
                                          // same gate and by the draw calls
// Translucent by default: the player can still see the character/menu behind
// the keys while typing. D2_KBALPHA=0-100 in env.txt overrides (100 = opaque,
// the old look); read once and clamped, like every other knob here.
//
// Below 100, drawing needs to READ whatever is already on screen to blend --
// on this console that means CDRAM, measured elsewhere in this project at
// ~814 ns PER PIXEL read (see d2gxm_kb_active below). So alpha<100 is only
// ever drawn this (CPU) way as a fallback: the sceGxm path composes it on
// the GPU instead (vita_gxm.cpp), which never touches CDRAM from the CPU at
// all. This function stays correct standalone (host tests, the older GDI
// presentation path, and the case where the GPU path isn't armed) but is
// SLOW below 100 -- never call it for that case when d2gxm_kb_active() is
// true, that CPU work would just be thrown away by the GPU draw underneath.
int g_kb_alpha = -1;
inline int kb_alpha(){
    if (g_kb_alpha < 0){
        const char* e = getenv("D2_KBALPHA");
        g_kb_alpha = e ? atoi(e) : 80;
        if (g_kb_alpha < 0) g_kb_alpha = 0; if (g_kb_alpha > 100) g_kb_alpha = 100;
    }
    return g_kb_alpha;
}
inline void draw_keyboard(uint32_t* fb){ d2kb::draw(g_kb, fb, SCR_W, SCR_H, kb_alpha()); }
// --- async present: the scale+flip runs on its OWN Vita core -----------------
// The guest emulation is single-core; the 960x544 palette scale (~2-5 ms of
// A9 time per frame) moves to a second CPU via a dedicated thread (the
// "CSMT" idea transposed). The producer memcpys the DIB (~0.2 ms) into a
// staging slot and signals; frames arriving while the thread is busy are
// dropped last-wins (display only — the game state is unaffected).
// D2VITA_ASYNC=0 falls back to the synchronous path.
//
// ---- D2_PRESENTZC: who does the 480 KB copy? ----------------------------
// Copying the DIB (up to 800x600 = 480 KB) is currently paid on USER_0, the
// core all guest threads are pinned to — i.e. the critical path. This knob
// moves that work to USER_2, the presentation thread.
//   0 (DEFAULT, historical behavior): the producer copies.
//   2: the producer PUBLISHES (pointer, w, h, bpp, palette) and WAITS for the
//      consumer to finish its own copy — the thread's first action. The work
//      moves cores; the producer only waits for the copy, not the scaling or
//      the flip.
//   1: same as 2 but WITHOUT waiting. The game overwrites the DIB as soon as
//      StretchBlt returns, so there's a real race between publish and copy,
//      and its symptom is torn frames. Mode 1 is for measurement only, never
//      a default.
// The palette (1 KB) is always copied on the producer side in every mode: it
// costs nothing, and pulling it out of the race removes a risk for no gain.
// Dimensionne sur l'ECRAN (960x544 = 522 240 o), pas sur 800x600 : avec
// D2_RES le jeu dessine desormais jusqu'a la taille de la dalle, et l'ancien
// tampon de 480 000 o faisait tomber l'image dans la garde SILENCIEUSE plus
// bas. +42 Ko par emplacement, deux emplacements.
constexpr size_t PRESENT_PX_MAX = 960u * 544u;
struct PresentSlot { uint8_t px[PRESENT_PX_MAX]; uint8_t pal[1024]; int w,h,bpp,fps10;
                     const uint8_t* src; };   // src==px => already copied by the producer
PresentSlot g_slot[2];
volatile int g_pub = 0;        // slot index published for the consumer
volatile int g_pending = 0;    // a frame is queued/being drawn
volatile int g_thread_run = 0;
SceUID g_sema = -1, g_pth = -1;
SceUID g_sema_copied = -1;     // D2_PRESENTZC=2: "copy done" handoff, producer -> consumer
int    g_zc = 0;               // 0 = producer copies (default)
void do_scale_and_flip(const PresentSlot* s);

int present_thread(SceSize, void*) {
    { unsigned relu = 0; const int m = d2vita_core_mask(0); const int rc = d2vita_pin_self(m, &relu);
      char s[112]; std::snprintf(s, sizeof s, "present: auto-epinglage masque=0x%x rc=0x%08x relu=0x%x", (unsigned)m, (unsigned)rc, relu);
      d2vita_progress(s); }
    while (g_thread_run) {
        sceKernelWaitSema(g_sema, 1, nullptr);
        if (!g_thread_run) break;
        PresentSlot* s = &g_slot[g_pub];
        // FIRST ACTION: close the race. Until this is done, the game can
        // rewrite the DIB out from under us.
        if (s->src && s->src != s->px)
            std::memcpy(s->px, s->src, (size_t)s->w * s->h * (s->bpp / 8));
        if (g_sema_copied >= 0) sceKernelSignalSema(g_sema_copied, 1);
        do_scale_and_flip(s);
        g_pending = 0;
    }
    return 0;
}

// ===========================================================================
// D2_PRESENTTHREAD=<core> — pipelined presentation, on another core
// ===========================================================================
// Absent: nothing changes (the historical async path above, with its
// last-wins drops, is the only one active). Present (0, 1, or 2): a
// dedicated thread is created and pinned to the requested core, and the
// render thread (USER_0) only, on each StretchBlt:
//   (a) WAITS, and only if the presenter is two frames behind (two slots: one
//       frame being displayed, one queued). In steady state it never waits:
//       conversion takes 2-5 ms against a 40 ms frame;
//   (b) copies the 8-bit DIB into the free slot plus THIS frame's palette
//       (the conversion depends on it, and it changes mid-game — fades,
//       flashes);
//   (c) posts a memory barrier, then publishes the sequence number.
// The presentation thread does the palette->32-bit conversion, the 960x544
// scaling, and sceDisplaySetFrameBuf, on its own core.
//
// Deliberate difference from the historical path: here NO frame is ever
// dropped (the producer waits), so latency is bounded to one frame, and the
// counters report the cost ("retard=" frames where the previous one wasn't
// displayed yet, "attente-rendu=" microseconds actually paid by the render
// thread). Every presented frame is produced by the SAME function
// (do_scale_and_flip) from the SAME inputs (DIB bytes + that frame's
// palette), so the framebuffer is identical by construction.
//
// D2_PRESENTZC=1 on top: the producer publishes a pointer instead of copying
// (the copy becomes the consumer's first action). This is for measurement,
// not a default: between publish and the end of the copy, the game can
// rewrite the DIB. The "course=" counter counts frames where that happened
// (a 1 KB sample re-read after the copy).
PresentSlot* const g_pt_slot = g_slot;      // same slots: the two paths are mutually exclusive
int      g_pt_core   = -1;                  // -1 = knob absent => historical path
volatile int g_pt_run = 0;
SceUID   g_pt_th     = -1;
volatile uint32_t g_pt_pub  = 0;            // frames published by the producer
volatile uint32_t g_pt_done = 0;            // frames presented by the consumer
// Proof counters (10 s window).
volatile unsigned  g_pt_images = 0;         // frames presented
volatile unsigned  g_pt_copies = 0;         // 8-bit copies done by the PRODUCER
volatile unsigned  g_pt_late   = 0;         // frames where the producer had to wait
volatile unsigned  g_pt_waitn  = 0;         // cumulative polling rounds
volatile unsigned  g_pt_waitus = 0;         // cumulative µs the render thread waited
volatile unsigned  g_pt_expire = 0;         // bounded waits that expired (thread stuck)
volatile unsigned  g_pt_race   = 0;         // D2_PRESENTZC: frames where the DIB moved
volatile int       g_pt_cpu    = -1;        // core READ BACK by the thread itself
int      g_pt_aff_rc = 0;                   // affinity pin return code
// 1 KB sample (32 cache lines of 32 B) spread across the whole DIB: race
// detector for zero-copy mode. Covers only 0.2% of the DIB — it can prove a
// race, never its absence.
uint8_t  g_pt_sample[2][1024];   // one per slot: two frames can be in flight
inline void pt_sample(const uint8_t* p, uint32_t sz, uint8_t* out) {
    const uint32_t step = sz / 32 ? sz / 32 : 1;
    for (int i = 0; i < 32; ++i) {
        uint32_t off = (uint32_t)i * step;
        if (off + 32 > sz) off = sz > 32 ? sz - 32 : 0;
        std::memcpy(out + i * 32, p + off, 32);
    }
}

int present_pipe_thread(SceSize, void*) {
    { const int core = g_pt_core;
      const int m = core == 0 ? SCE_KERNEL_CPU_MASK_USER_0 : core == 1 ? SCE_KERNEL_CPU_MASK_USER_1
                  : core == 3 ? (int)WX86_CPU_MASK_USER_3 : SCE_KERNEL_CPU_MASK_USER_2;
      unsigned relu = 0; const int rc = d2vita_pin_self(m, &relu);
      char s[112]; std::snprintf(s, sizeof s, "present-pipe: auto-epinglage masque=0x%x rc=0x%08x relu=0x%x", (unsigned)m, (unsigned)rc, relu);
      d2vita_progress(s); }
    {   // self-reported liveness: the thread itself states which core it's running on
        SceKernelThreadInfo ti; std::memset(&ti, 0, sizeof ti); ti.size = sizeof ti;
        int rt = sceKernelGetThreadInfo(sceKernelGetThreadId(), &ti);
        g_pt_cpu = (rt < 0) ? -1 : (int)ti.currentCpuId;
        char m[128];
        std::snprintf(m, sizeof m, "present: fil arme (demande=coeur %d, epinglage rc=0x%08x, coeur relu=%d, prio=%d)",
                      g_pt_core, (unsigned)g_pt_aff_rc, g_pt_cpu,
                      sceKernelGetThreadCurrentPriority());
        d2vita_progress(m); }
    unsigned spin = 0;
    while (g_pt_run) {
        if (g_pt_done == g_pt_pub) {         // nothing to do
            // Wake pattern: short poll (the producer publishes roughly every
            // ~40 ms, but we don't want to pay for a kernel object every
            // frame), then nap. No condition variable.
            if (++spin < 2000) continue;   // ~20-50 us of polling
            sceKernelDelayThread(500);      // then nap: ~2000 wakes/s, no kernel object
            continue;
        }
        spin = 0;
        __sync_synchronize();                // pair with the producer's barrier
        PresentSlot* s = &g_pt_slot[g_pt_done & 1u];
        if (s->src && s->src != s->px) {     // D2_PRESENTZC: the copy happens HERE
            const uint32_t sz = (uint32_t)s->w * s->h * (s->bpp / 8);
            std::memcpy(s->px, s->src, sz);
            uint8_t now[1024]; pt_sample(s->src, sz, now);
            if (std::memcmp(now, g_pt_sample[g_pt_done & 1u], sizeof now)) ++g_pt_race;
        }
        do_scale_and_flip(s);
        // The core is READ BACK periodically, not just once at startup: an
        // accepted pin (rc=0) doesn't prevent migration, which is exactly
        // what a boot-time-only reading could never reveal.
        if ((++g_pt_images & 255u) == 0u) {
            SceKernelThreadInfo ti; std::memset(&ti, 0, sizeof ti); ti.size = sizeof ti;
            if (sceKernelGetThreadInfo(sceKernelGetThreadId(), &ti) >= 0)
                g_pt_cpu = (int)ti.currentCpuId;
        }
        __sync_synchronize();
        ++g_pt_done;                         // frees the slot for the producer
    }
    d2vita_progress("present: arret demande, fil termine");
    return 0;
}

// Producer. Returns true once the pipelined path has taken ownership of the frame.
bool pt_publish(const uint8_t* pixels, int w, int h, int bpp,
                const uint8_t* palette, int fps10) {
    // (a) LATENCY BOUNDED TO ONE FRAME. Two slots: one frame can be presenting
    //     while the next is staged. The render thread only waits if the
    //     presenter is two frames behind — never in steady state (2-5 ms
    //     conversion against a 40 ms frame). "retard=" counts frames where
    //     the previous one wasn't displayed yet; "attente-rendu=" is what the
    //     render thread actually paid.
    // In zero-copy mode the published pointer points at the LIVE DIB, so only
    // ONE frame is allowed in flight, otherwise the previous slot would
    // describe a frame the game has already fully repainted over.
    const uint32_t vol = g_zc ? 1u : 2u;
    if (g_pt_pub != g_pt_done) ++g_pt_late;
    if ((uint32_t)(g_pt_pub - g_pt_done) >= vol) {
        const uint64_t t0 = sceKernelGetProcessTimeWide();
        unsigned tours = 0;
        while ((uint32_t)(g_pt_pub - g_pt_done) >= vol) {
            if (++tours < 400) continue;                  // short poll
            // BOUNDED wait: a stuck presenter must never freeze the game
            // (same doctrine as mode 2's handshake).
            if (sceKernelGetProcessTimeWide() - t0 > 100000ull) {  // 100 ms
                ++g_pt_expire;
                return false;   // fall back: caller presents synchronously
            }
            sceKernelDelayThread(100);
        }
        g_pt_waitn  += tours;
        g_pt_waitus += (unsigned)(sceKernelGetProcessTimeWide() - t0);
    }
    // (b) the free slot is the one the consumer isn't reading.
    PresentSlot* sl = &g_pt_slot[g_pt_pub & 1u];
    const uint32_t sz = (uint32_t)w * h * (bpp / 8);
    // The palette is ALWAYS captured together with the frame: the conversion
    // depends on it, and it changes between frames (fades, flashes).
    if (bpp == 8 && palette) std::memcpy(sl->pal, palette, 1024);
    if (g_zc) { sl->src = pixels; pt_sample(pixels, sz, g_pt_sample[g_pt_pub & 1u]); }
    else      { std::memcpy(sl->px, pixels, sz); sl->src = sl->px; ++g_pt_copies; }
    sl->w = w; sl->h = h; sl->bpp = bpp; sl->fps10 = fps10;
    // (c) barrier THEN publish: the consumer must never see the sequence
    //     number before the bytes it describes.
    __sync_synchronize();
    ++g_pt_pub;
    return true;
}

void* alloc_fb(SceUID* uid) {
    // Framebuffers prefer CDRAM (256 KiB-aligned). On real hardware the
    // extended-memory app mode can make CDRAM unavailable — fall back to main
    // RAM (1 MiB-aligned) and LOG the outcome: a silent null here means the
    // game runs blind behind an eternal black screen.
    uint32_t sz = (SCR_W * SCR_H * 4 + 0x3FFFF) & ~0x3FFFFu;
    *uid = sceKernelAllocMemBlock("d2_fb", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, sz, nullptr);
    if (*uid < 0) {
        char m[64]; std::snprintf(m, sizeof m, "fb: CDRAM alloc failed 0x%08x, trying main RAM", (unsigned)*uid);
        d2vita_progress(m);
        uint32_t sz2 = (SCR_W * SCR_H * 4 + 0xFFFFF) & ~0xFFFFFu;
        *uid = sceKernelAllocMemBlock("d2_fb", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, sz2, nullptr);
    }
    if (*uid < 0) { d2vita_progress("fb: ALL allocs failed — display disabled"); return nullptr; }
    void* base = nullptr;
    if (sceKernelGetMemBlockBase(*uid, &base) < 0) { d2vita_progress("fb: GetMemBlockBase failed"); return nullptr; }
    return base;
}
} // namespace
static void kb_open_for_edit_hit(int gx, int gy);   // click on the field reopens the panel

// blend_px used to live in radial_menu::draw_detail, shared with the radial
// menu's own CPU blitter -- removed there by b34f0bc ("le compositer sur le
// GPU (81 ms par image supprimes)"), which measured ~814 ns per CDRAM pixel
// READ back to blend, ~57 ms/frame of the menu's 81 ms regression, and says
// explicitly not to reintroduce CPU compositing for THAT rendering path.
// draw_reticle below is a different scale, not the same call: a target
// diamond (~40 px) plus at most one loot bracket (~50 px), a couple hundred
// blended pixels at alpha=220 versus the menu's full wedge+icon atlas -- at
// ~814 ns/px that is worst-case low hundreds of microseconds, not tens of
// milliseconds, so it is kept local (not shared back into radial_menu.h,
// which stays GPU-only on principle) rather than ported to the GPU path.
// Not console-measured; if this overlay is ever seen costing real frame
// time, follow the menu/keyboard's own precedent and move it there.
static void blend_px(uint32_t* fb, int W, int H, int x, int y,
                      uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (x < 0 || x >= W || y < 0 || y >= H || a == 0) return;
    const size_t o = (size_t)y * W + x;
    if (a == 255) { fb[o] = 0xFF000000u | ((uint32_t)b << 16) | ((uint32_t)g << 8) | r; return; }
    const uint32_t dst = fb[o];
    const uint8_t dr = (uint8_t)(dst & 0xFF), dg = (uint8_t)((dst >> 8) & 0xFF), db = (uint8_t)((dst >> 16) & 0xFF);
    const uint8_t nr = (uint8_t)(((uint32_t)r * a + (uint32_t)dr * (255 - a)) / 255);
    const uint8_t ng = (uint8_t)(((uint32_t)g * a + (uint32_t)dg * (255 - a)) / 255);
    const uint8_t nb = (uint8_t)(((uint32_t)b * a + (uint32_t)db * (255 - a)) / 255);
    fb[o] = 0xFF000000u | ((uint32_t)nb << 16) | ((uint32_t)ng << 8) | nr;
}

// A diamond on the current aim target (gold once the game is verified to
// hover it, white before) and cyan corner brackets on the item-assist focus.
// No ground-aim dot: the click lands where the cursor already is, so the
// cursor IS that marker.
// Game -> screen uses the same stretch as the presentation (vita_gxm.cpp).
static void draw_reticle(uint32_t* fb) {
    const OverlayPub ov = overlay_read();
    if (!ov.retHas && !ov.lootHas) return;
    const int gw = g_game_w > 0 ? g_game_w : 800, gh = g_game_h > 0 ? g_game_h : 600;
    if (ov.retHas) {
        const int cx = ov.retX * SCR_W / gw, cy = ov.retY * SCR_H / gh - 8;
        const uint8_t r = ov.retVer ? 255 : 240, g = ov.retVer ? 200 : 240, b = ov.retVer ? 60 : 240;
        for (int d = 0; d <= 10; ++d) {
            blend_px(fb, SCR_W, SCR_H, cx - 10 + d, cy - d, r, g, b, 220);
            blend_px(fb, SCR_W, SCR_H, cx + 10 - d, cy - d, r, g, b, 220);
            blend_px(fb, SCR_W, SCR_H, cx - 10 + d, cy + d, r, g, b, 220);
            blend_px(fb, SCR_W, SCR_H, cx + 10 - d, cy + d, r, g, b, 220);
        }
    }
    // Corner brackets around the selected item's label: centered on the
    // rect the game itself laid out, sized to it (0 = no label this frame,
    // fall back to a fixed marker on the item's own tile).
    auto bracket = [&](int lootX, int lootY, int lootW, int lootH, uint8_t r, uint8_t g, uint8_t b) {
        const int cx = lootX * SCR_W / gw, cy = lootY * SCR_H / gh;
        const int hw = lootW > 0 ? (lootW * SCR_W / gw) / 2 + 3 : 12;
        const int hh = lootH > 0 ? (lootH * SCR_H / gh) / 2 + 3 : 12;
        for (int d = 0; d <= 6; ++d) {
            blend_px(fb, SCR_W, SCR_H, cx - hw, cy - hh + d, r, g, b, 220);
            blend_px(fb, SCR_W, SCR_H, cx - hw + d, cy - hh, r, g, b, 220);
            blend_px(fb, SCR_W, SCR_H, cx + hw, cy - hh + d, r, g, b, 220);
            blend_px(fb, SCR_W, SCR_H, cx + hw - d, cy - hh, r, g, b, 220);
            blend_px(fb, SCR_W, SCR_H, cx - hw, cy + hh - d, r, g, b, 220);
            blend_px(fb, SCR_W, SCR_H, cx - hw + d, cy + hh, r, g, b, 220);
            blend_px(fb, SCR_W, SCR_H, cx + hw, cy + hh - d, r, g, b, 220);
            blend_px(fb, SCR_W, SCR_H, cx + hw - d, cy + hh, r, g, b, 220);
        }
    };
    if (ov.lootHas) bracket(ov.lootX, ov.lootY, ov.lootW, ov.lootH, 80, 220, 255);   // cyan
}

// ---- pointer drawn on the frame that is ALREADY on screen ------------------
// A guest that is not D2 repaints when IT decides to: the 2026-12-10 log has
// nine presents in 105 s while the left stick moved the pointer through dozens
// of positions, so the port's own cursor marker only jumped whenever the game
// happened to redraw -- "the analog does not move the mouse". This draws the
// marker straight into the buffer the display is showing, saving the pixels it
// covers so it can move without a trail. A presented frame rewrites the whole
// buffer and voids the saved patch (do_scale_and_flip clears it).
static uint32_t* g_ptr_fb = nullptr;
static int       g_ptr_x = 0, g_ptr_y = 0, g_ptr_ok = 0;
// When the last frame reached the display (µs). do_scale_and_flip stamps it;
// the input tick reads it to learn that the guest has gone quiet, so the
// keyboard can be painted by re-presenting that same frame (d2vita_repaint_last).
static volatile uint64_t g_last_flip_us = 0;
static uint32_t  g_ptr_save[16 * 24];
static const unsigned char kPtrArrow[12] = {
    0x80,0xC0,0xE0,0xF0,0xF8,0xFC,0xFE,0xFF,0xF8,0xDC,0x88,0x00 };
// Shapes for the two other cursors EMPIRES asks Windows for (2026-12-16):
// 0x7f02 IDC_WAIT (busy) and 0x7f8b IDC_HELP, which the game pairs with its
// "mcursors" hand frame (FUN_0044abb0 loads 0x7f8b + frame 6). Same 8x12 grid
// and 2x drawing as the arrow.
static const unsigned char kPtrWait[12] = {
    0xFF,0x81,0x5A,0x5A,0x24,0x18,0x18,0x24,0x5A,0x5A,0x81,0xFF };
static const unsigned char kPtrHand[12] = {
    0x10,0x30,0x30,0x3F,0x3F,0x1F,0x1F,0x1F,0x0F,0x07,0x03,0x00 };
// The game's cursor kind (LoadCursorA id, see win32_shims_window.cpp;
// declared in win32_shims_window.h, included at the top of this file).
static const unsigned char* port_ptr_bits(){
    const uint32_t k = wx86_cursor_kind() & 0xffffu;
    static uint32_t lastK = 0xffffffffu; static int nl = 0;
    if (k != lastK && nl < 8) { ++nl; lastK = k; char m[96];
        std::snprintf(m, sizeof m, "curseur: forme du pointeur pour id 0x%04x (%s)", k,
                      k == 0x7f02 ? "sablier" : (k == 0x7f8b ? "main" : "fleche"));
        d2vita_progress(m); }
    if (k == 0x7f02) return kPtrWait;
    if (k == 0x7f8b) return kPtrHand;
    return kPtrArrow;                       // 0x7f00 (defaut) et tout le reste
}
static void pointer_erase(){
    if (!g_ptr_ok || !g_ptr_fb) { g_ptr_ok = 0; return; }
    for (int gy = 0; gy < 24; ++gy) {
        uint32_t* row = g_ptr_fb + (size_t)(g_ptr_y + gy) * SCR_W + g_ptr_x;
        for (int gx = 0; gx < 16; ++gx) row[gx] = g_ptr_save[gy * 16 + gx];
    }
    g_ptr_ok = 0;
}
// D2_NOCURSOR=1 hides THIS marker too, not only the legacy one in
// do_scale_and_flip. Without it a player could never see what the guest
// paints, and EMPIRES does paint its own pointer from INTERFAC.DRS: the port
// marker then sits on top of the real cursor and the two disagree, because the
// guest repaints far less often than the input tick moves this one.
static bool pointer_hidden(){
    static const bool off = []{ const char* e = std::getenv("D2_NOCURSOR");
        return e && !(e[0] == '0' && e[1] == 0); }();
    return off;
}
// True while the arrow belongs to the PRESENTED FRAME (Age of Empires: it asks
// for the Windows cursor and paints no pointer of its own). Drawn in
// do_scale_and_flip so it is in every frame, not only after a stick move.
// D2_AOECURSOR=0 restores the move-only marker.
static bool aoe_cursor_on(){
    static const bool on = []{ const char* e = std::getenv("D2_AOECURSOR");
        return !(e && e[0] == '0' && e[1] == 0); }();
    return on;
}
// The guest's own pointer, as reported by the DDraw layer: set on the first
// keyed BltFast straight onto the primary (EMPIRES' FUN_00508000, flags 0x11).
// Two markers were harmless while the guest's sprite arrived with a black
// background, but from the 2026-12-13 14:19 run it is keyed and correct: the
// guest paints the real cursor, this marker sits at the stick position, and the
// player sees the two swap -- the flicker. D2_AOECURSOR=1 keeps this marker for
// an A/B; D2_NOCURSOR=1 still hides it.
extern "C" int ddraw_guest_pointer(void) __attribute__((weak));
static bool guest_cursor(){
    static const bool force = []{ const char* e = std::getenv("D2_AOECURSOR");
        return e && e[0] == '1' && e[1] == 0; }();
    if (force) return false;
    return ddraw_guest_pointer && ddraw_guest_pointer();
}
// The game's own screen cursor is OFF ([screen+0x128] == 0): the main-menu and
// Save Game / message-box dialogs hide it and rely on the Windows arrow. The
// 0.2.3 save screen (15:15 log, 126 s) had ptr=1 and en=0, so the marker was
// hidden and the player had no cursor at all (screenshots shot_2/disp_2).
// Keep the port marker when the guest pointer flag is on but its cursor is off.
extern "C" int ddraw_guest_cursor_shown(void) __attribute__((weak));
static bool game_cursor_hidden(){
    return ddraw_guest_cursor_shown && !ddraw_guest_cursor_shown();
}
static bool port_arrow_needed(){ return !guest_cursor() || game_cursor_hidden(); }
int d2vita_repaint_last();      // defined below; the cursor re-present uses it
// Arrow into a 32-bit framebuffer at SCREEN px,py (tip at the top-left).
static void draw_port_arrow(uint32_t* fb, int px, int py){
    if (!fb) return;
    if (px < 0) px = 0; if (py < 0) py = 0;
    if (px > SCR_W - 17) px = SCR_W - 17; if (py > SCR_H - 24) py = SCR_H - 24;
    const unsigned char* bits = port_ptr_bits();
    for (int gy = 0; gy < 12; ++gy)
        for (int gx = 0; gx < 8; ++gx) {
            if (!(bits[gy] & (0x80 >> gx))) continue;
            for (int sy = 0; sy < 2; ++sy)
                for (int sx = 0; sx < 2; ++sx) {
                    const int qx = px + gx * 2 + sx, qy = py + gy * 2 + sy;
                    blend_px(fb, SCR_W, SCR_H, qx, qy, 255, 200, 72, 255);
                    blend_px(fb, SCR_W, SCR_H, qx + 1, qy, 0, 0, 0, 255);
                }
        }
}
void d2vita_pointer_at(int px, int py){        // SCREEN pixels, arrow tip
    if (pointer_hidden()) { pointer_erase(); return; }
    // The guest paints its own pointer (g_guestPtr, set by the DDraw keyed blit
    // at 0x03a08238): never add a second one. This entry point writes straight
    // into the buffer just shown, so the guest_cursor() gate inside
    // do_scale_and_flip (the presented-frame arrow) does NOT cover it, and the
    // fall-through below drew the gold marker again. 2026-12-13 report: the
    // game's spade and the gold marker were on screen together while the stick
    // moved. Revert: delete this block.
    if (guest_cursor() && !game_cursor_hidden()) { pointer_erase(); return; }
    // The presented frame carries the arrow for an AoE guest (do_scale_and_flip),
    // so there is nothing to draw here. A menu can stand still for minutes, and
    // the guest then presents nothing: ask for the last frame again, and the
    // arrow is composited at the new place. Same 50 ms floor as the key panel.
    // Without this the stick moved the guest pointer but the player saw no
    // cursor move at all (report of 2026-12-11).
    if (aoe_cursor_on() && port_arrow_needed() && !g_padst_seen) {
        pointer_erase();
        static uint64_t lastPtrUs = 0;
        const uint64_t nowPtr = sceKernelGetProcessTimeWide();
        if (lastPtrUs && nowPtr - lastPtrUs < 50000ull) return;
        lastPtrUs = nowPtr;
        (void)d2vita_repaint_last();
        return;
    }
    if (!g_inited || !g_fb[0]) return;
    uint32_t* fb = g_fb[g_cur ^ 1];            // the buffer last given to the display
    pointer_erase();
    if (px < 0) px = 0; if (py < 0) py = 0;
    if (px > SCR_W - 17) px = SCR_W - 17; if (py > SCR_H - 24) py = SCR_H - 24;
    g_ptr_fb = fb; g_ptr_x = px; g_ptr_y = py;
    for (int gy = 0; gy < 24; ++gy) {
        uint32_t* row = fb + (size_t)(py + gy) * SCR_W + px;
        for (int gx = 0; gx < 16; ++gx) g_ptr_save[gy * 16 + gx] = row[gx];
    }
    for (int gy = 0; gy < 12; ++gy)
        for (int gx = 0; gx < 8; ++gx) {
            if (!(kPtrArrow[gy] & (0x80 >> gx))) continue;
            for (int sy = 0; sy < 2; ++sy)
                for (int sx = 0; sx < 2; ++sx) {
                    const int qx = px + gx * 2 + sx, qy = py + gy * 2 + sy;
                    // Gold, not white: the 2026-12-10 report is "still the
                    // white cursor". The harness is right -- Empires asks for
                    // the WINDOWS cursor (LoadCursorA IDC_ARROW 0x7F00, and
                    // 0x7F02 IDC_WAIT while it loads) and paints no pointer of
                    // its own, so this marker IS the game's cursor. Its own art
                    // is gold on black; matching that removes the mismatch the
                    // player sees without pretending the game drew it.
                    blend_px(fb, SCR_W, SCR_H, qx, qy, 255, 200, 72, 255);
                    blend_px(fb, SCR_W, SCR_H, qx + 1, qy, 0, 0, 0, 255);
                }
        }
    g_ptr_ok = 1;
}

// ---- the name typed into the GUEST's own 'edit' control ---------------------
// EMPIRES creates a real EDIT child for the player name and then presents no
// frame at all, so its EDIT control never paints what the player typed: the
// name stayed invisible (2026-12-10 report). The port holds the text in its own
// control model (wx86_child_text) and the child's rectangle (wx86_child_rect),
// so it can draw the name where the box is. The text never comes from the
// keyboard echo: nothing is invented, and no password is drawn here.
// Weak on purpose: host tests link this unit without the USER32 shims.
extern "C" uint32_t wx86_child_text(uint32_t h, char* buf, int cap) __attribute__((weak));
extern "C" uint32_t wx86_child_focus(void) __attribute__((weak));
extern "C" int      wx86_child_rect(uint32_t h, int* x, int* y, int* w, int* ht) __attribute__((weak));
// Enumerates the children that HOLD TEXT (see wx86_child_box in
// win32_shims_user32_d2.cpp). Weak like the rest: host tests link this unit
// without the USER32 shims and then simply draw no name box.
extern "C" int      wx86_child_box(int i, uint32_t* h, int* x, int* y, int* w, int* ht) __attribute__((weak));
// Defined with the repaint queue far below: sets the flag the tick retries.
static void kb_force_repaint(void);
static void kb_edit_draw(uint32_t* fb){
    if (!fb || !wx86_child_box || !wx86_child_text) return;
    using namespace d2kb::draw_detail;
    // Every child with text, not only the FOCUSED one: the game's dialog takes
    // the focus away on OK (and on every click elsewhere), and the name then
    // disappeared from the screen although the guest had read it back.
    for (int i = 0; i < 4; ++i) {
        uint32_t h = 0; int gx = 0, gy = 0, gw = 0, gh = 0;
        if (!wx86_child_box(i, &h, &gx, &gy, &gw, &gh)) break;
        if (gw <= 2 || gh <= 2) continue;               // a hidden 1x1 helper child
        char t[72]; wx86_child_text(h, t, (int)sizeof t);
        const int n = (int)strlen(t);
        if (n <= 0) continue;
        // The box belongs to the NAME screen: draw it only while that screen
        // lives. EMPIRES keeps the child window alive after OK -- the
        // 2026-12-10 22:xx log still relays WM_CHAR to 0x042010e0 at 192 s,
        // long after the name was read back -- so "the child holds text"
        // stayed true for the rest of the run and the box was still painted
        // on the campaign screen: "the input is stuck on the campaign
        // screen". Live = the panel is open, or the child holds the focus,
        // or it lost it less than 8 s ago (the guest moves the focus to OK as
        // soon as the player confirms, and the name must stay readable while
        // the dialog is still on screen). The 8 s window only decides
        // whether a LATER frame draws it; the port still keeps no state of
        // its own about the game.
        int x0, y0, x1, y1;
        game_to_screen(gx, gy, &x0, &y0);
        game_to_screen(gx + gw, gy + gh, &x1, &y1);
        const int w = x1 - x0, hh = y1 - y0;
        const bool fits = (w >= 12 && hh >= 12 && x1 >= 0 && y1 >= 0 && x0 < SCR_W && y0 < SCR_H);
        if (!fits) continue;
        // WHEN THE NAME IS ON SCREEN. The guest's EDIT never paints its text, so
        // this box is the ONLY place the name exists on screen. The gate here
        // used to be a plain 8 s timer after the panel closed: the 2026-12-13
        // 21:0x run typed 4 characters at 88 s, pressed ENTER at 94 s, and the
        // box left at 116 s while that dialog was STILL up -- the field the
        // player had filled read empty ("the name is still not input"). The
        // picture behind the box decides instead: while it is unchanged the
        // dialog is still there, so the name stays; as soon as the guest shows
        // another screen the box is retired (the 2026-12-11 defect, a box
        // painted over the campaign screen and the map). 256 sampled pixels of
        // the box plus a 24 px ring; 92 % identical counts as the same picture.
        // D2_EDITBOXS=0 keeps only the picture test (no timer at all).
        //
        // 2026-12-15 15:22: the 2 s keep-after-close window WAS the defect.
        // While it ran it also RE-CAPTURED the ring (`back[i][k] = cc`), so the
        // picture test could never fail afterwards: ENTER at 46 s, the guest
        // drew the Campaign screen at 46 s, and the white box stayed on top of
        // it until the 3 s hard cap fired at 51 s. The player reports it as
        // "the keyboard input does not hide when I click ENTER". The picture
        // test alone decides now: the ring is captured only while the panel is
        // open, so the first repaint after the close sees the new screen and
        // retires the box at once. D2_EDITBOXS is gone; D2_EDITBOXMAX still
        // caps a box whose screen never changes.
        static uint64_t liveAt[4] = { 0, 0, 0, 0 };
        static uint32_t slotH[4] = { 0, 0, 0, 0 };
        static uint32_t back[4][256];
        static int backN[4] = { 0, 0, 0, 0 };
        if (slotH[i] != h) { slotH[i] = h; liveAt[i] = 0; backN[i] = 0; }
        const uint64_t nowUs = d2vita_now_us();
        // ONE name box per keyboard session: the edit child that had the focus
        // when the keyboard opened (g_kb_edit_hwnd, see kb_open_now). This
        // forces the old Campaign box (0x042010a0, "qq") to retire as soon as
        // the Save Game dialog opens its keyboard for 0x04201690.
        if (g_kb_edit_hwnd && h != g_kb_edit_hwnd) { liveAt[i] = 0; continue; }
        if (g_kb.open && g_kb_edit_hwnd && h == g_kb_edit_hwnd) liveAt[i] = nowUs;
        if (!liveAt[i]) continue;                       // never lived: nothing to show
        // HARD CAP, and it wins over the picture test below.
        //
        // The test alone can keep this box forever: when the screen the player
        // returns to LOOKS like the screen the name dialog was opened from, the
        // sampled pixels never change and the box is never retired. The
        // 2026-12-14 20:xx report is exactly that -- "after inputting my player
        // name the input box stays on screen until I move the stick", because
        // moving the pointer is what finally changes the picture. A box drawn
        // by the PORT must never outlive the guest's dialog by more than a few
        // seconds, whatever the pixels say.
        // D2_EDITBOXMAX=<seconds> (default 6, 0 = no cap).
        // 3 s, not 6: the player still reported "the input stays on the
        // campaign screen until I move the stick" (2026-12-15 12:12).
        static int capUs = -1;
        if (capUs < 0) { const char* e = getenv("D2_EDITBOXMAX");
            capUs = e ? atoi(e) * 1000000 : 3000000; if (capUs < 0) capUs = 0; }
        if (!g_kb.open && capUs > 0 && (nowUs - liveAt[i]) > (uint64_t)capUs) {
            static int saidCap = 0;
            if (saidCap < 4) { ++saidCap; char m[128];
                std::snprintf(m, sizeof m, "edit: boite retiree hwnd=0x%08x (duree max %d s)", h, capUs / 1000000);
                d2vita_progress(m); }
            liveAt[i] = 0;
            kb_force_repaint();                 // take it off the screen now
            continue;
        }
        // THE GUEST STOPS PRESENTING once the name dialog is gone: the
        // 2026-12-15 12:12 log shows five seconds of `msg=0x113` and no frame
        // after ENTER, so this overlay was never repainted and the retires
        // above could not run -- the box left only when the stick moved and
        // the guest drew again. Ask for a repaint every 500 ms while the panel
        // is closed, so the cap and the picture test actually fire.
        if (!g_kb.open) {
            static uint64_t lastAsk = 0;
            if (nowUs - lastAsk > 500000ull) { lastAsk = nowUs; kb_force_repaint(); }
        }
        {
            const int pad = 24;
            int ax = x0 - pad, ay = y0 - pad, aw = w + 2 * pad, ah = hh + 2 * pad;
            if (ax < 0) ax = 0;
            if (ay < 0) ay = 0;
            if (aw > SCR_W - ax) aw = SCR_W - ax;
            if (ah > SCR_H - ay) ah = SCR_H - ay;
            int k = 0, same = 0;
            int step = (aw > 0 && ah > 0) ? (aw * ah) / 256 : 1;
            if (step < 1) step = 1;
            for (int p = 0; p < aw * ah && k < 256; p += step) {
                const int yy = ay + p / aw, xx = ax + p % aw;
                // NEVER sample the box's own pixels: the port draws them, so
                // they are identical in every frame whatever the game shows
                // behind. With them counted, the picture test could not fail
                // and the box stayed over the campaign screen until the player
                // moved the stick (2026-12-15 09:47: ENTER at 40 s, the
                // campaign list drawn at 41 s, the box retired at 44 s by the
                // 24 px ring alone). Only the ring decides now.
                if (xx >= x0 && xx < x0 + w && yy >= y0 && yy < y0 + hh) continue;
                const uint32_t cc = fb[(size_t)yy * SCR_W + xx];
                if (k < backN[i] && cc == back[i][k]) ++same;
                if (g_kb.open) back[i][k] = cc;         // the dialog the name belongs to
                ++k;
            }
            if (g_kb.open) backN[i] = k;
            else if (k < 32 || backN[i] != k || same * 100 < k * 92) {
                static int said = 0;
                if (said < 4) { ++said; char m[128];
                    std::snprintf(m, sizeof m, "edit: boite retiree hwnd=0x%08x (ecran change)", h);
                    d2vita_progress(m); }
                liveAt[i] = 0;
                kb_force_repaint();             // take it off the screen now
                continue;
            }
        }
        rect(fb, SCR_W, SCR_H, x0, y0, w, hh, rgb(0xFF,0xFF,0xFF), 100);   // the box EDIT would fill
        frame(fb, SCR_W, SCR_H, x0, y0, w, hh, rgb(0x40,0x40,0x40), 100);
        const int sc = 1, chw = 8 * sc, lh = 16 * sc;
        int letters = 0;
        for (int k = 0; k < n && 3 + (k + 1) * chw <= w - 3; ++k) {
            ch(fb, SCR_W, SCR_H, t[k], x0 + 3 + k * chw, y0 + (hh - lh) / 2, sc, rgb(0,0,0), 100);
            ++letters; }
        // One line per DISTINCT box/length/place, 8 at most: it says whether the
        // name reached the screen, and where the box was put, without the text.
        // `lettres=` counts the cells drawn: 0 with n>0 means the glyph table
        // has nothing to draw, which is a different defect from "no text".
        { static uint32_t lastH = 0; static int lastN = -1, lastX = 0, lastY = 0, lastL = -1; static int said = 0;
          if (said < 8 && (h != lastH || n != lastN || x0 != lastX || y0 != lastY || letters != lastL)) {
              lastH = h; lastN = n; lastX = x0; lastY = y0; lastL = letters; ++said;
              char m[176];
              std::snprintf(m, sizeof m,
                  "edit: boite dessinee hwnd=0x%08x n=%d lettres=%d jeu=(%d,%d,%d,%d) ecran=(%d,%d,%dx%d)",
                  h, n, letters, gx, gy, gw, gh, x0, y0, w, hh);
              d2vita_progress(m); } }
        if (3 + (n + 1) * chw <= w - 3)                 // caret: the typing goes somewhere
            rect(fb, SCR_W, SCR_H, x0 + 3 + n * chw, y0 + (hh - lh) / 2, 2, lh, rgb(0,0,0), 100);
    }
}

// Boot-line panel: state and definition live further down (after present_init
// has created the framebuffers it borrows). Declared here because the overlay
// pass below draws it on the GXM path, and the GDI path draws it in
// do_scale_and_flip.
static void bootlines_draw(uint32_t* fb);

// Overlays for the sceGxm path: the GPU has already written the frame, so
// only the counter and keyboard remain to draw. Same code as the GDI path —
// two different drawings of the same digits would eventually drift apart.
void d2vita_overlay(uint32_t* fb) {
    if (!fb) return;
    static int fps_en = -1;
    if (fps_en < 0) { const char* e = getenv("D2VITA_FPS"); fps_en = (e && *e && std::strcmp(e, "0") != 0); }
    // Frame rate measured HERE: the Glide path doesn't go through the GDI
    // path's counter, and reusing that one would show a frozen number.
    static uint64_t t0 = 0; static unsigned n = 0; static int fps10 = 0;
    const uint64_t now = sceKernelGetProcessTimeWide();
    if (!t0) t0 = now;
    if (++n >= 30) { const uint64_t dt = now - t0; if (dt) fps10 = (int)((uint64_t)n * 10000000ull / dt);
                     n = 0; t0 = now; }
    if (fps_en) draw_fps(fb, fps10);
    draw_reticle(fb);
    bootlines_draw(fb);   // live boot/shim lines while the guest starts
    // Etiquette de build (haut droite) : "<VERSION>+<12 hex>[-dirty]", la
    // meme chaine que le rapport de crash (crashreport/build_id.h). Sert a
    // lever l'ambiguite sur une capture d'ecran de rapport de bug -- le
    // 23/09/2026, un joueur a signale un defaut deja corrige la veille sans
    // qu'on puisse savoir s'il avait la correction ou une build plus vieille.
    // Actif par defaut ; D2VITA_BUILDTAG=0 la masque. Reutilise la police du
    // clavier (d2kb::draw_detail::text) plutot que d'en dupliquer une.
    static int buildtag_en = -1;
    if (buildtag_en < 0) { const char* e = getenv("D2VITA_BUILDTAG"); buildtag_en = !(e && !std::strcmp(e, "0")); }
    if (buildtag_en) {
        const char* id = d2cr::build_id();
        const int n = (int)std::strlen(id);
        const int S = 1, GW = 8, GH = 16;
        const int wpx = n * GW * S + 8, hpx = GH * S + 8;
        const int X0 = SCR_W - wpx - 4, Y0 = 4;
        for (int y = 0; y < hpx; ++y)
            for (int x = 0; x < wpx; ++x)
                fb[(size_t)(Y0 + y) * SCR_W + (X0 + x)] = 0xFF000000u;
        d2kb::draw_detail::text(fb, SCR_W, SCR_H, id, X0 + 4, Y0 + 4, S, 0xFFFFFFFFu);
    }
    // Opaque, or the GPU path isn't armed: draw here, same as always (write
    // only, never reads CDRAM back -- always fast). Translucent AND armed:
    // skip it, d2gxm_submit's own scene-injected quad composes it on the GPU
    // instead (vita_gxm.cpp) -- drawing it here too would blend it TWICE.
    if (g_kb.open && !(kb_alpha() < 100 && d2gxm_kb_active())) draw_keyboard(fb);
    kb_edit_draw(fb);        // the guest's name box, which its own EDIT never paints
    // The radial menu now composes entirely on the GPU (vita_gxm.cpp,
    // d2gxm_ui_active()) -- opening it is already gated on that path being
    // armed (see the Select handler below), so there is no CPU fallback to
    // draw here; doing so would blend it a second time.
    // Controls-help icon/panel: only ever active on D2's literal title
    // screen (d2ch_title_active_cached, maintained by d2vita_input_tick).
    if (d2ch_title_active_cached) d2ch::draw(g_ch, fb, SCR_W, SCR_H);
}

const d2kb::State* d2vita_kb_state() { return g_kb.open ? &g_kb : nullptr; }
int d2vita_kb_alpha() { return kb_alpha(); }

const radial_menu::State* d2vita_radial_state() { return g_rm.open ? &g_rm : nullptr; }

void d2vita_present_init() {
    if (g_inited) return;
    { char b[96]; std::snprintf(b, sizeof b, "present: build %s", d2cr::build_id());
      d2vita_progress(b); }
    for (int i = 0; i < 2; ++i) {
        g_fb[i] = (uint32_t*)alloc_fb(&g_fb_uid[i]);
        if (g_fb[i]) std::memset(g_fb[i], 0, SCR_W * SCR_H * 4);
    }
    { const char* z = getenv("D2_PRESENTZC"); g_zc = z ? atoi(z) : 0;
      if (g_zc < 0 || g_zc > 2) g_zc = 0; }
    // D2_PRESENTTHREAD=<core>: pipelined path (see the block above). Absent
    // => nothing new is created and the historical path runs unchanged.
    { const char* pt = getenv("D2_PRESENTTHREAD");
      const char* a0 = getenv("D2VITA_ASYNC");
      // D2VITA_ASYNC=0 is still the MASTER switch for the synchronous
      // fallback (used to put all presentation back on USER_0 for an A/B
      // subtraction): it therefore also disables the pipeline, otherwise the
      // same env.txt would say two contradictory things and the subtraction
      // measurement would be wrong.
      if (pt && *pt && !(a0 && !std::strcmp(a0, "0"))) {
        int core = atoi(pt);
        // `3` = the FOURTH core (0x00080000), never proven live: the 10s
        // window's "4th core probe" must report "0x80000 ACCEPTED" before
        // using it. If refused, the pin's rc is logged and the thread stays
        // wherever the kernel put it.
        if (core < 0 || core > 3) core = 2;
        g_pt_core = core;
        const unsigned mask = core == 0 ? SCE_KERNEL_CPU_MASK_USER_0
                            : core == 1 ? SCE_KERNEL_CPU_MASK_USER_1
                            : core == 3 ? (unsigned)WX86_CPU_MASK_USER_3
                                        : SCE_KERNEL_CPU_MASK_USER_2;
        g_pt_th = sceKernelCreateThread("d2_present_pipe", present_pipe_thread,
                                        0x10000100, 64 * 1024, 0, 0, nullptr);
        if (g_pt_th >= 0) {
            g_pt_run = 1;
            // The pin's rc is READ BACK and logged: discarding the rc of a
            // ChangeThreadCpuAffinityMask call has already let an unverified
            // assumption pass for a measured fact once before. The thread
            // then republishes the core it's ACTUALLY running on.
            g_pt_aff_rc = wx86_vita_pin_thread(g_pt_th, (int)mask, nullptr);
            // Same registry as the other host threads: the "coeurs:" line
            // must cover this thread too, otherwise the read-back inventory
            // has a gap exactly on its heaviest tenant.
            d2vita_core_register("present-pipe", g_pt_th, mask, g_pt_aff_rc);
            int rc = sceKernelStartThread(g_pt_th, 0, nullptr);
            if (rc < 0) { g_pt_run = 0; g_pt_core = -1;
                char m[112]; std::snprintf(m, sizeof m,
                    "present: StartThread KO (rc=0x%08x) — repli chemin historique", (unsigned)rc);
                d2vita_progress(m); }
        } else { g_pt_core = -1;
            d2vita_progress("present: CreateThread KO — repli chemin historique"); }
      } }
    const char* as = getenv("D2VITA_ASYNC");
    if (!g_pt_run && (!as || std::strcmp(as, "0"))) {
        g_sema = sceKernelCreateSema("d2_present", 0, 0, 1, nullptr);
        if (g_zc == 2) g_sema_copied = sceKernelCreateSema("d2_copied", 0, 0, 1, nullptr);
        g_pth  = sceKernelCreateThread("d2_present", present_thread, 0x10000100,
                                       64 * 1024, 0, 0, nullptr);
        if (g_sema >= 0 && g_pth >= 0) {
            g_thread_run = 1;
            // D2_COEURS position 0. Default "2" = USER_2, matching prior
            // behavior exactly. rc CHECKED and LOGGED (the "coeurs:" line):
            // on hardware, a requested pin is not always an obtained one.
            const unsigned pmask = (unsigned)d2vita_core_mask(0);
            const int prc = wx86_vita_pin_thread(g_pth, (int)pmask, nullptr);
            d2vita_core_register("present", g_pth, pmask, prc);
            sceKernelStartThread(g_pth, 0, nullptr);
            char m[128];
            std::snprintf(m, sizeof m, "present: async thread on core %d (rc=0x%08x) (D2_PRESENTZC=%d%s)",
                          pmask == SCE_KERNEL_CPU_MASK_USER_0 ? 0 : pmask == SCE_KERNEL_CPU_MASK_USER_1 ? 1 : 2,
                          (unsigned)prc,
                          g_zc, (g_zc == 2 && g_sema_copied < 0) ? " — sema KO, repli mode 0" : "");
            if (g_zc == 2 && g_sema_copied < 0) g_zc = 0;   // no handshake => no race
            d2vita_progress(m);
        } else d2vita_progress("present: async unavailable, synchronous");
    }
    g_inited = true;
}

// ===========================================================================
//  BOOT LINES — what the panel shows while the guest is still starting
// ===========================================================================
// Why this exists: DirectDraw is the first thing that can put pixels on the
// panel, so everything before it was a black screen with the reason living
// only in boot_progress.txt. AOE's start-up now fails with "Could not
// initialize graphics system" and the panel is the difference between "stuck"
// and "told you why".
//
// Bounded and allocation-free by construction: a ring of fixed 78-byte lines,
// a try-lock that is never waited on (a dropped line beats a stalled shim), a
// memcpy on the push side and a 200 ms throttle on the self-drawn flip. The
// push side may run on any thread; the draw side only ever writes pixels.
constexpr int BL_LINES = 10;
constexpr int BL_COLS  = 78;      // 78 x 8 px at scale 1, with margins, in 960
char     g_bl[BL_LINES][BL_COLS + 1];
int      g_bl_head = 0;           // next slot to write
int      g_bl_count = 0;          // slots filled (<= BL_LINES)
bool     g_bl_dirty = false;      // something new since the last self-drawn frame
int      g_bl_lock = 0;           // __atomic_test_and_set, never spun on
uint64_t g_bl_last_us = 0;
unsigned g_bl_frames = 0;         // real presented frames; retires the panel
int      g_bl_en = -1;            // D2VITA_BOOTLINES=0 hides the panel

static bool bl_enabled() {
    if (g_bl_en < 0) { const char* e = getenv("D2VITA_BOOTLINES");
                       g_bl_en = !(e && !std::strcmp(e, "0")); }
    return g_bl_en != 0;
}
// Visibility of the panel only. 0 = auto (shown while the guest starts, gone
// once it draws a menu), 1 = forced on, 2 = forced off. Select (see
// bl_toggle) switches between 1 and 2. The log FILE, the frame counter and
// the alive counter keep running in every state: this flag never touches
// them, it only stops the drawing.
volatile int g_bl_show = 0;
static bool bl_visible() {
    if (!bl_enabled()) return false;
    if (g_bl_show == 1) return true;
    if (g_bl_show == 2) return false;
    return g_bl_frames < 90u;          // auto: the menu owns the screen now
}
static bool bl_lock()   { return !__atomic_test_and_set(&g_bl_lock, __ATOMIC_ACQUIRE); }
static void bl_unlock() { __atomic_clear(&g_bl_lock, __ATOMIC_RELEASE); }

// Draws the last BL_LINES onto a frame that is about to be flipped. Opaque
// backdrop, then the existing keyboard font: one font in this codebase, never a
// second copy (see controls_help.h's note on the same point).
static void bootlines_draw(uint32_t* fb) {
    if (!fb || !bl_visible()) return;   // gone once the game draws, or Select hid it
    char lines[BL_LINES][BL_COLS + 1];
    if (!bl_lock()) return;                  // never wait on the writer
    const int n = g_bl_count;
    for (int i = 0; i < n; ++i) {
        const int slot = (g_bl_head - n + i + 2 * BL_LINES) % BL_LINES;
        std::memcpy(lines[i], g_bl[slot], BL_COLS + 1);
    }
    g_bl_dirty = false;
    bl_unlock();
    if (!n) return;
    const int LH = 16, X0 = 8, Y0 = 24;      // 24 clears the FPS line, x 8 clears the edge
    const int wpx = BL_COLS * 8 + 8, hpx = n * LH + 8;
    for (int y = 0; y < hpx; ++y) {
        uint32_t* row = fb + (size_t)(Y0 + y) * SCR_W + X0;
        for (int x = 0; x < wpx; ++x) row[x] = 0xFF000000u;   // write only, never read back
    }
    for (int i = 0; i < n; ++i)
        d2kb::draw_detail::text(fb, SCR_W, SCR_H, lines[i], X0 + 4, Y0 + 4 + i * LH, 1, 0xFFD0D0D0u);
}

// Short notice drawn over the picture for a few seconds (WinHelpA).
static void help_notice_draw(uint32_t* fb) {
    const int ttl = g_helpTtl;
    if (!fb || ttl <= 0) return;
    g_helpTtl = ttl - 1;
    using namespace d2kb::draw_detail;
    const int W = 660, H = 76;
    const int x = (SCR_W - W) / 2, y = 36;
    rect(fb, SCR_W, SCR_H, x, y, W, H, rgb(0x14, 0x10, 0x08));
    frame(fb, SCR_W, SCR_H, x, y, W, H, rgb(0xC8, 0xA1, 0x4A));
    text(fb, SCR_W, SCR_H, "HELP", x + 16, y + 12, 2, rgb(0xC8, 0xA1, 0x4A));
    text(fb, SCR_W, SCR_H, "The PC help file (empires.hlp) is not available on PS Vita.",
         x + 16, y + 44, 1, rgb(0xE0, 0xD4, 0xBA));
}

// Before the guest's first Flip nothing else ever writes the panel, so put the
// lines up ourselves — at most five times a second, and never into the buffer
// the first real frame is about to use.
// Select: show or hide the on-screen log panel. The caller gives the edge.
static void bl_toggle() {
    // Debounce: one state change per 200 ms, whatever the button does. The
    // edge test in the input tick already needs a release, this only stops a
    // noisy contact from flipping the panel several times in one press.
    static uint64_t last = 0;
    const uint64_t now = sceKernelGetProcessTimeWide() / 1000ull;
    if (last && now - last < 200000ull) return;
    last = now;
    // Toggle what the PLAYER SEES, not the raw mode. From the "auto" state the
    // old test (g_bl_show == 1 ? 2 : 1) turned a VISIBLE panel into "forced on",
    // i.e. the first press changed nothing on screen -- exactly the "Select does
    // not remove the debug text" report of 2026-12-09.
    g_bl_show = bl_visible() ? 2 : 1;
    char m[96];
    std::snprintf(m, sizeof m, "osd: journal a l'ecran %s (bouton Select)",
                  g_bl_show == 1 ? "affiche" : "masque");
    d2vita_progress(m);
}

// Music start = the guest runs on its own, so the log panel has done its job.
// Requirement (2026-12-09): hide the debug overlay by itself once the music
// plays, without a Select press. AUTO mode only (g_bl_show == 0): when the
// player forced the panel ON with Select, that choice wins. Select keeps
// toggling in every state, so the panel is never out of reach. Called from the
// mixer (audio thread), so it writes one flag and nothing else; the input tick
// writes the log line, where log I/O cannot delay a grain.
static volatile int g_osd_music_hid = 0;
extern "C" void d2vita_osd_autohide_music(void) {
    if (g_bl_show != 0) return;          // 2 = already hidden, 1 = player asked for it
    g_bl_show = 2;
    g_osd_music_hid = 1;
}

// Is the port's keyboard panel open? Asked by the USER32 shims before they relay
// a key to the guest's name box (win32_shims_user32_d2.cpp): the guest never
// moves the focus off that child, so this is the only signal that the box -- and
// the guest object behind it -- is still alive. Relaying after the panel closed
// called the subclass proc with a reused object and killed the console (the
// 2026-12-13 Square crash). Weak on the caller's side.
extern "C" int wx86_edit_open(void) { return g_kb.open ? 1 : 0; }

// The guest painted its start text: the panel has done its job. Unlike the
// music trigger above this one is unconditional — the first screen the player
// reads must be clean, whatever the player forced before. The ring is emptied
// as well, so a later Select shows only lines written AFTER this point; the
// log file keeps everything. Called from the TextOutA path (guest thread).
static volatile int g_osd_text_hid = 0;
int d2vita_repaint_last();          // defined below; declared here for the line under
// Main menu reached (game state etat=2, written by the jeu probe below): the
// boot log panel is no longer needed. Same behaviour as the start-text trigger:
// unconditional, ring emptied, Select can show it again. The log file keeps
// every line.
static volatile int g_osd_menu_hid = 0;
static void d2vita_osd_hide_on_menu(void) {
    if (__atomic_exchange_n(&g_osd_menu_hid, 1, __ATOMIC_ACQ_REL)) return;
    g_bl_show = 2;
    if (bl_lock()) { g_bl_count = 0; g_bl_head = 0; g_bl_dirty = false; bl_unlock(); }
    d2vita_progress("menu principal: debut (etat=2) -- journal a l'ecran efface, Select pour reafficher");
    if (bl_lock()) { g_bl_count = 0; g_bl_head = 0; g_bl_dirty = false; bl_unlock(); }
    (void)d2vita_repaint_last();
}

extern "C" void d2vita_osd_hide_on_text(void) {
    if (__atomic_exchange_n(&g_osd_text_hid, 1, __ATOMIC_ACQ_REL)) return;
    g_bl_show = 2;
    if (bl_lock()) { g_bl_count = 0; g_bl_head = 0; g_bl_dirty = false; bl_unlock(); }
    d2vita_progress("osd: journal efface (texte de demarrage vu) -- fichier intact, Select pour reafficher");
    // The line above went into the ring: drop it again, or Select would show
    // exactly the one line this trigger exists to get rid of.
    if (bl_lock()) { g_bl_count = 0; g_bl_head = 0; g_bl_dirty = false; bl_unlock(); }
    // The panel is composited into the frame at present time, and nothing
    // presents again until the GUEST does. EMPIRES can wait minutes: the
    // 2026-12-11 log has a 55 s frame, the menu labels at 58-61 s, then no
    // present for 220 s, so the debug text stayed on the screen it was drawn
    // into (the "green box and debug txt" report). One repaint clears it now.
    (void)d2vita_repaint_last();
}

static void bootlines_maybe_solo_flip() {
    if (!bl_visible() || !g_inited || !g_fb[1] || g_bl_frames != 0u || !g_bl_dirty) return;
    const uint64_t now = sceKernelGetProcessTimeWide();
    if (g_bl_last_us && now - g_bl_last_us < 200000ull) return;
    g_bl_last_us = now;
    // g_cur is 0 until the first flip, so the presenter is writing g_fb[0]:
    // borrowing g_fb[1] means the panel can never race a real frame.
    uint32_t* fb = g_fb[1];
    std::memset(fb, 0, (size_t)SCR_W * SCR_H * 4);
    bootlines_draw(fb);
    SceDisplayFrameBuf d;
    std::memset(&d, 0, sizeof d);
    d.size        = sizeof d;
    d.base        = fb;
    d.pitch       = SCR_W;
    d.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    d.width       = SCR_W;
    d.height      = SCR_H;
    sceDisplaySetFrameBuf(&d, SCE_DISPLAY_SETBUF_NEXTFRAME);
}

void d2vita_bootline(const char* line) {
    if (!line || !*line || !bl_enabled()) return;
    const size_t len = std::strlen(line);
    const size_t n   = len < (size_t)BL_COLS ? len : (size_t)BL_COLS;
    if (!bl_lock()) return;                  // dropped, never waited on
    char* dst = g_bl[g_bl_head];
    std::memcpy(dst, line, n);
    dst[n] = 0;
    g_bl_head = (g_bl_head + 1) % BL_LINES;
    if (g_bl_count < BL_LINES) ++g_bl_count;
    g_bl_dirty = true;
    bl_unlock();
    bootlines_maybe_solo_flip();
}

// ---- L + Start: screenshot on the path EMPIRES presents through -----------
// The Glide/GXM presenter has its own capture (vita_gxm.cpp: D2_GXMSHOT, and
// L + Start served inside d2gxm_submit), but EMPIRES draws through THIS path,
// so L + Start wrote NOTHING for it: the request was only ever served by a
// GXM submit, and AoE makes none. The file is taken right before
// sceDisplaySetFrameBuf, once every overlay (keyboard, name box, log panel,
// pointer) is drawn: it is exactly the frame the player is looking at.
// 24-bit BMP, same layout as the GXM capture (the framebuffer is A8B8G8R8:
// R,G,B,alpha in memory, rows bottom-to-top in the file).
extern "C" { __attribute__((weak)) void d2gxm_shot_request(void); }
static volatile int g_shot_pending = 0;
// D2_SHOTBURST=<n>: one L+Start dumps the next n PRESENTED frames instead of
// one (default 1 = the old behaviour, 16 at most: 16 x 1.5 MB on the card).
// A smear is a fact about CONSECUTIVE pictures, and one screenshot can never
// show whether the port showed a frame the guest was still drawing. With n
// frames in a row, three answers are separated: pictures that fill in
// progressively = a half-drawn frame reached the screen; two pictures that
// alternate = a real flicker; n identical, corrupt pictures = the guest's own
// buffer already held that picture, so the fault is in a copy, not in pacing.
// D2_SHOTBURST=0: no pictures at all, the press only arms the copy trace. Each
// BMP blocks the guest for 3 s to 6 s, so a burst cannot show a smear that
// happens at a click.
static int shot_burst_n() {
    static const int v = []{ const char* e = std::getenv("D2_SHOTBURST");
                             int n = e ? std::atoi(e) : 1;
                             return n < 0 ? 0 : (n > 16 ? 16 : n); }();
    return v;
}
static int g_shot_burst = 0;      // frames still to dump after an L+Start
// The copy trace (D2_BLITTRACE=<n>, ddraw_emul.cpp) is armed by the SAME press:
// the pictures and the copies that made them come from one run, so a copy that
// lands in the wrong place can be named next to the frame that shows it.
extern "C" { __attribute__((weak)) void ddraw_trace_arm(int n); }
// The same press dumps the game's big surfaces (ddraw_emul.cpp: surf_dump_all),
// so the picture of every stage of the frame comes from one moment.
// D2_SURFDUMP=<n> (default 1, 0 = off).
extern "C" { __attribute__((weak)) void ddraw_surf_dump_arm(int n); }
extern "C" void d2vita_shot_request(void) {
    g_shot_pending = 1;
    if (ddraw_trace_arm) {
        const char* e = std::getenv("D2_BLITTRACE");
        const int n = e ? std::atoi(e) : 0;
        if (n > 0) ddraw_trace_arm(n);
    }
    if (ddraw_surf_dump_arm) {
        const char* e = std::getenv("D2_SURFDUMP");
        const int n = e ? std::atoi(e) : 1;
        if (n > 0) ddraw_surf_dump_arm(n);
    }
    if (d2gxm_shot_request) d2gxm_shot_request();   // Glide/GXM guest: served there
    { char m[96]; std::snprintf(m, sizeof m,
          "capture: demande (L+Start) -- %d image(s) consecutive(s) au prochain affichage",
          shot_burst_n());
      d2vita_progress(m); }
}
// `prefix` names the file family: "shot" is the frame the port is about to
// show, "disp" is the buffer the PANEL is showing at this instant. The player
// reports a whole-screen flicker with the map still; only the second one can
// say what the panel really has on screen.
static void bmp_write_fb(const uint32_t* px, const char* prefix, unsigned& n) {
    if (!px) return;
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    char path[64];
    std::snprintf(path, sizeof path, "ux0:data/AOE2/%s_%u.bmp", prefix, ++n);
    FILE* f = std::fopen(path, "wb");
    if (!f) { char m[128]; std::snprintf(m, sizeof m, "capture: %s IMPOSSIBLE (fopen)", path);
              d2vita_progress(m); return; }
    const uint32_t w = (uint32_t)SCR_W, h = (uint32_t)SCR_H, row = w * 3u, img = row * h;
    uint8_t hdr[54]; std::memset(hdr, 0, sizeof hdr);
    hdr[0] = 'B'; hdr[1] = 'M';
    auto put32 = [&](int off, uint32_t v) {
        hdr[off] = (uint8_t)v; hdr[off+1] = (uint8_t)(v >> 8);
        hdr[off+2] = (uint8_t)(v >> 16); hdr[off+3] = (uint8_t)(v >> 24); };
    put32(2, 54u + img); put32(10, 54u); put32(14, 40u); put32(18, w); put32(22, h);
    hdr[26] = 1; hdr[28] = 24; put32(34, img);
    std::fwrite(hdr, 1, sizeof hdr, f);
    static uint8_t line[4096 * 3];
    for (uint32_t y = h; y-- > 0; ) {
        const uint32_t* s = px + (size_t)y * w;
        for (uint32_t x = 0; x < w; ++x) {
            const uint32_t c = s[x];
            line[x*3+0] = (uint8_t)(c >> 16); line[x*3+1] = (uint8_t)(c >> 8); line[x*3+2] = (uint8_t)c; }
        std::fwrite(line, 1, row, f);
    }
    std::fclose(f);
    char m[176];
    std::snprintf(m, sizeof m, "capture: %s ecrit (%ux%u) en %u us",
                  path, (unsigned)w, (unsigned)h,
                  (unsigned)(sceKernelGetProcessTimeWide() - t0));
    d2vita_progress(m);
}
static void shot_write_fb(const uint32_t* px) { static unsigned n = 0; bmp_write_fb(px, "shot", n); }
static void disp_write_fb(const uint32_t* px) { static unsigned n = 0; bmp_write_fb(px, "disp", n); }

// THE GUEST'S OWN PICTURE, before the port scales it: src_N.bmp, written at the
// same present as shot_N.bmp but at the guest's own size (800x600 for EMPIRES),
// so a pixel here is a pixel the guest's surface held.
// The 2026-12-14 burst (shot_1..8) shows the wrongness INSIDE the picture: the
// top bar and the panel sit at the right place while the map is black with a
// few strips of terrain, so the port's scaler is not sheared. That leaves two
// places: the guest's surface (its copies and locks), or the port's scale.
// One pair of files separates them: a clean src_N.bmp next to a wrong
// shot_N.bmp means the scaler; a wrong src_N.bmp means the guest's surface.
// D2_SHOTSRC=<n>: source pictures kept per burst (default 3, 0 = none).
static int shot_src_n() {
    static const int v = []{ const char* e = std::getenv("D2_SHOTSRC");
                             int n = e ? std::atoi(e) : 3;
                             return n < 0 ? 0 : (n > 8 ? 8 : n); }();
    return v;
}
static int g_src_burst = 0;      // source pictures still to write after an L+Start
static void shot_write_src(const PresentSlot* sfr) {
    if (!sfr) return;
    const int w = sfr->w, h = sfr->h, bpp = sfr->bpp;
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) return;
    static unsigned n = 0;
    char path[64];
    std::snprintf(path, sizeof path, "ux0:data/AOE2/src_%u.bmp", ++n);
    FILE* f = std::fopen(path, "wb");
    if (!f) { char m[128]; std::snprintf(m, sizeof m, "capture: %s IMPOSSIBLE (fopen)", path);
              d2vita_progress(m); return; }
    const uint32_t row = (uint32_t)w * 3u, img = row * (uint32_t)h;
    uint8_t hdr[54]; std::memset(hdr, 0, sizeof hdr);
    hdr[0] = 'B'; hdr[1] = 'M';
    auto put32 = [&](int off, uint32_t v) {
        hdr[off] = (uint8_t)v; hdr[off+1] = (uint8_t)(v >> 8);
        hdr[off+2] = (uint8_t)(v >> 16); hdr[off+3] = (uint8_t)(v >> 24); };
    put32(2, 54u + img); put32(10, 54u); put32(14, 40u); put32(18, (uint32_t)w);
    put32(22, (uint32_t)h); hdr[26] = 1; hdr[28] = 24; put32(34, img);
    std::fwrite(hdr, 1, sizeof hdr, f);
    static uint8_t line[4096 * 3];
    for (int y = h; y-- > 0; ) {
        const uint8_t* s = sfr->px + (size_t)y * (size_t)w * (size_t)(bpp / 8);
        if (bpp == 8) {
            for (int x = 0; x < w; ++x) { const uint8_t* p = sfr->pal + (size_t)s[x] * 4;
                line[x*3+0] = p[2]; line[x*3+1] = p[1]; line[x*3+2] = p[0]; }   // pal is B,G,R,0
        } else if (bpp == 32) {
            const uint32_t* q = (const uint32_t*)s;
            for (int x = 0; x < w; ++x) { const uint32_t c = q[x];
                line[x*3+0] = (uint8_t)(c >> 16); line[x*3+1] = (uint8_t)(c >> 8);
                line[x*3+2] = (uint8_t)c; }
        } else {
            for (int x = 0; x < w; ++x) { line[x*3+0] = 0; line[x*3+1] = 0; line[x*3+2] = 0; }
        }
        std::fwrite(line, 1, row, f);
    }
    std::fclose(f);
    char m[176];
    std::snprintf(m, sizeof m, "capture: %s ecrit (%dx%dx%d, image du jeu AVANT echelle)",
                  path, w, h, bpp);
    d2vita_progress(m);
}

namespace {
// Consumer: scale one staged frame to the screen and flip. Runs on the
// present thread (async) or inline (fallback). Same pixel path as before:
// per-frame ABGR32 palette expansion, 4:1 unrolled LUT loop, duplicate
// output rows memcpy'd.
extern float g_cx, g_cy;      // cursor in GAME coords (input tick, later in this file)
// Counts the frames where the write target was still the buffer the display
// was scanning (see the guard in do_scale_and_flip). Reported with
// "frames presented".
static volatile unsigned g_waitN = 0;
// CADENCE. The picture the panel gets is static and correct (2026-12-14 run:
// `chg=0`, `pair=0`, `ecart=0..10` of 16 320 samples), yet the player sees the
// whole screen flicker with the map still. Nothing in the pixels can explain
// that, so this measures the FLIP ITSELF: the time between two flips, the
// longest gap, and how often two flips land inside one display frame
// (`samevbl=`). A flip the panel never has a vblank to consume is the one
// remaining way a still picture can strobe.
static unsigned long long g_cadN = 0, g_cadSameV = 0, g_cadGapSum = 0, g_cadGapMax = 0;
static unsigned long long g_cadFast = 0, g_cadSlow = 0, g_cadLastUs = 0;
static int g_cadLastVc = -1;
// DOES THE DISPLAY ALTERNATE BETWEEN TWO DIFFERENT PICTURES?
//
// `identiques=` lives in the DDraw layer and samples the GUEST surface with
// 4 096 byte loads, i.e. 1 pixel in 128: it can call two frames "identical"
// while whole rows differ. The player reports a flicker with the map NOT
// moving, so this samples the FRAMEBUFFER itself, 1 pixel in 32, right before
// the flip, and compares it with (a) the previous frame drawn (`chg=` pairs
// whose picture changed, `px=` sampled pixels that changed) and (b) the buffer
// the display is still scanning (`pair=`). `pair=` near the frame count means
// the panel alternates between two pictures that differ: that IS the flicker.
// D2_FBPAIR=0 turns it off.
static unsigned long long g_fbChg = 0, g_fbChgPx = 0, g_fbPair = 0;
// D2_PRESENTPACED, three modes. The 2026-12-14 19:37 run (mode 1) stopped the
// whole-screen flicker, so the flip timing was the cause; mode 2 tests whether
// the same protection can be had WITHOUT the rate loss of mode 1 (that run fell
// from 52 flips/s to 24).
//   0 = flips wherever they land (the old behaviour)
//   1 = wait for the start of a display frame, then flip: one flip per display
//       frame at most, always at the same point in the period. Stops the flicker
//       but costs frame rate, because the wait blocks the guest.
//   2 = wait only when this flip would land in the display frame that already
//       consumed one (`samevbl=`): removes the double flip, keeps the rate.
//       TESTED 2026-12-14 20:01: `samevbl=0` on every window and the flicker
//       came BACK. So the flicker is the flip PHASE, not a double flip: only
//       mode 1 (same point in every display frame) keeps it away.
// File scope, because the 500-frame census lives in d2vita_present().
static int present_paced() {
    static const int v = []{ const char* e = std::getenv("D2_PRESENTPACED");
                             int m = e ? std::atoi(e) : 0;
                             return m < 0 ? 0 : (m > 2 ? 2 : m); }();
    return v;
}
void do_scale_and_flip(const PresentSlot* sfr) {
    g_last_flip_us = sceKernelGetProcessTimeWide();
    const int w = sfr->w, h = sfr->h, bpp = sfr->bpp;
    const uint8_t* pixels = sfr->px;
    // Boot log panel: retire it once the guest presents a picture of its own.
    // The g_bl_frames < 90 rule (bl_visible) assumes steady presents, but the
    // AoE2 2026-12-23 log shows 6 presents to 29 s (all blank), then only a
    // few when the menu is redrawn, so the panel stayed on the main menu. A
    // non-blank source frame is the same signal the DDraw layer logs as
    // "non-nuls", and it needs no game-specific addresses. AUTO only
    // (g_bl_show == 0): a panel forced ON with Select is left alone.
    if (g_bl_show == 0 && bl_enabled() && pixels) {
        const size_t step = (size_t)(bpp == 8 ? 1 : bpp == 16 ? 2 : 4);
        const size_t n = (size_t)w * (size_t)h * step;
        for (size_t i = 0; i < n; i += 97u) {
            if (!pixels[i]) continue;
            g_bl_show = 2;
            if (bl_lock()) { g_bl_count = 0; g_bl_head = 0; g_bl_dirty = false; bl_unlock(); }
            d2vita_progress("osd: journal efface (premiere image du jeu affichee) -- Select pour reafficher");
            break;
        }
    }
    // SEAM DETECTOR -- the flicker instrument.
    //
    // A tear is a hard jump in brightness between two adjacent scan lines: the
    // guest wrote the top of a new picture and not the bottom. Nothing else on
    // a game screen makes a clean one-line step of 40 levels, so this tells a
    // tear apart from motion (which changes slowly, line by line).
    //
    // It reads the picture BEFORE scaling, so a seam reported here is the
    // guest's own: the port captured half a redraw. No seam here, with flicker
    // still seen, puts the defect at the flip instead.
    //
    // One flip in 15 (the tear lasts one flip, so a sample is enough), 8 pixels
    // per line, 12 lines at most. D2_SEAM=0 turns it off.
    { static const int on = []{ const char* e = std::getenv("D2_SEAM");
                                return !(e && e[0] == '0' && e[1] == 0); }();
      static unsigned tick = 0; static int said = 0;
      if (on && (++tick % 15u) == 0 && said < 12 && pixels && w > 16 && h > 16) {
          const int step = (bpp == 8) ? 1 : (bpp == 16 ? 2 : 4);
          const size_t pitch = (size_t)w * (size_t)step;
          int prevL = -1, bestJump = 0, bestRow = -1;
          for (int y = 0; y < h; ++y) {
              const uint8_t* rp = pixels + (size_t)y * pitch;
              int sum = 0;
              for (int c = 0; c < 8; ++c) {
                  const uint8_t* p = rp + (size_t)((w * (2 * c + 1)) / 16) * (size_t)step;
                  sum += (bpp == 8) ? (int)p[0]
                                   : (int)((77u * p[0] + 150u * p[1] + 29u * p[2]) >> 8);
              }
              const int l = sum / 8;
              if (prevL >= 0) {
                  const int d = (l > prevL) ? (l - prevL) : (prevL - l);
                  if (d > bestJump) { bestJump = d; bestRow = y; }
              }
              prevL = l;
          }
          if (bestJump >= 40) {
              ++said;
              char m[144];
              std::snprintf(m, sizeof m,
                            "seam: saut de %d niveaux ligne %d/%d (image %dx%d %dbpp) -> le jeu a ete capture a moitie redessine",
                            bestJump, bestRow, h, w, h, bpp);
              d2vita_progress(m);
          }
      } }
    uint32_t* dst = g_fb[g_cur];
    // NEVER WRITE THE BUFFER THE DISPLAY IS SCANNING OUT.
    //
    // Two framebuffers and one sceDisplaySetFrameBuf(NEXTFRAME) per presented
    // frame, with no relation between the present rate and the vblank: EMPIRES
    // presents ~45 frames/s (bursts above 60), the panel scans at 60 Hz. When a
    // present lands inside the display period that is still showing `dst`, the
    // CPU rewrites the very bytes being read out, line by line. The player sees
    // the top of the new picture over the bottom of the old one: the in-game
    // flicker, and the smear behind everything that moves.
    //
    // The 2026-12-13 log made this the only candidate left: the DDraw layer
    // hands over the SAME picture on 305-342 frames out of 368-456 per 10 s
    // (`present=`/`identiques=`), so the guest is not repainting a different
    // full screen that often -- the defect is at the flip, not in the guest.
    //
    // The fix is one vblank of patience: if `dst` is the buffer on screen, wait
    // for the scan to move to the other one (the flip queued by the previous
    // frame guarantees it does). Bounded to two waits per frame, so a display
    // that never updates cannot hang the presenter. D2_PRESENTWAIT=0 restores
    // the old behaviour (write straight into the scanned buffer).
    static const int flipwait = []{ const char* e = getenv("D2_PRESENTWAIT");
                                    return (e && e[0] == '0' && e[1] == 0) ? 0 : 1; }();
    // D2_PRESENTPACED=1: wait for the start of a display frame, then flip. One
    // flip per display frame at most, always at the same point in the period.
    // Off by default: an A/B knob, so a run with it at 1 and a run at 0 measure
    // the same build.
    const int paced = present_paced();
    if (flipwait) {
        for (int tries = 0; tries < 2; ++tries) {
            SceDisplayFrameBuf cur;
            std::memset(&cur, 0, sizeof cur);
            cur.size = sizeof cur;
            if (sceDisplayGetFrameBuf(&cur, SCE_DISPLAY_SETBUF_IMMEDIATE) != 0) break;
            if (cur.base != dst) break;                  // the scan is elsewhere: free
            ++g_waitN;
            sceDisplayWaitVblankStart();
        }
    }
    // D2_PRESENT_WX86=1: use the engine's shared scaling code
    // (third_party/winx86, src/platform/present_scale.cpp) instead of the
    // local loop below. Both are proven byte-for-byte identical
    // (winx86/tools/present_scale_selftest.cpp, self-verified via bit-flip
    // fault injection).
    //
    // Default is 1. D2_PRESENT_WX86=0 restores the old local path, kept as a
    // fallback until further confirmed in real play; it will be removed once
    // that happens.
    static const int use_wx86 = []{ const char* e = getenv("D2_PRESENT_WX86");
                                    return (e && *e == '0') ? 0 : 1; }();
    // D2_PRESENT_CMP=1: output-identity oracle, on real game frames. Both
    // paths run on the SAME input in the SAME call, and their output bytes
    // are compared.
    //
    // Not FBHASH: FBHASH hashes the DIB, i.e. this function's INPUT, before
    // any scaling — it would report "identical" no matter what the scaler
    // does, making it a comparator that can't actually fail for this check.
    //
    // Not two separate runs compared: the game runs in real time, so two
    // passes are never at the same frame. Comparing within the same call
    // removes that problem entirely.
    //
    // D2_PRESENT_CMPTEST=1 corrupts one pixel of the engine path's output
    // before comparing, to prove the comparator can actually detect a
    // difference — an oracle that has never failed proves nothing.
    static const int cmp_on = []{ const char* e = getenv("D2_PRESENT_CMP");
                                  return e && *e == '1' ? 1 : 0; }();
    static const int cmp_test = []{ const char* e = getenv("D2_PRESENT_CMPTEST");
                                    return e && *e == '1' ? 1 : 0; }();
    // ENGINE leg computed SEPARATELY when the oracle is armed. The historical
    // leg fills `dst` right after, via the normal path; the comparison
    // happens at the end of the function, before overlays.
    // In oracle mode, `dst` ALWAYS gets the historical path and `alt` gets
    // the engine's: the comparison controls this, not the current default.
    const int path_wx86 = cmp_on ? 0 : use_wx86;
    uint32_t* alt = nullptr;
    if (cmp_on) {
        static uint32_t* altBuf = (uint32_t*)std::malloc((size_t)SCR_W * SCR_H * 4);
        if (altBuf) {
            alt = altBuf;
            const wx86::DstRect full{0, 0, SCR_W, SCR_H};
            wx86::scale_blit(alt, SCR_W, full, pixels, w, h, w * (bpp / 8),
                             bpp == 8 ? wx86::SrcFormat::Pal8 : wx86::SrcFormat::Bgra32,
                             sfr->pal);
            if (cmp_test) alt[(size_t)SCR_W * (SCR_H / 2) + SCR_W / 2] ^= 1u;
        }
    }
    if (path_wx86) {
        // Même choix d'aspect que le chemin GXM. fit_rect() existait déjà dans
        // le moteur (et est couvert par present_scale_selftest) mais n'était
        // appelé nulle part : le port étirait toujours en plein écran.
        const wx86::DstRect r = wx86::fit_rect(w, h, SCR_W, SCR_H, !aspect_iso());
        if (r.x > 0 || r.y > 0) {
            // Les bandes ne sont écrites par personne : sans ça elles gardent
            // l'image de la frame précédente.
            std::memset(dst, 0, (size_t)SCR_W * SCR_H * 4);
        }
        // Published on EVERY frame, not only when the picture has bands: the
        // map (origin + scale) is what turns a game pixel into a screen pixel,
        // so after a resolution change (640x480 -> 800x600) the old rect used
        // to stay in use — the pointer and the touch then landed off the
        // control the player saw.
        d2vita_set_present_map((float)r.x, (float)r.y,
                               (float)w / (float)r.w, (float)h / (float)r.h);
        wx86::scale_blit(dst, SCR_W, r, pixels, w, h, w * (bpp / 8),
                         bpp == 8 ? wx86::SrcFormat::Pal8 : wx86::SrcFormat::Bgra32,
                         sfr->pal);
        // P8: AOE selects the system cursor (LoadCursorA/SetCursor, no ShowCursor)
        // and nothing else paints it. Only while the guest wants one, and never for
        // a D2 guest, which paints its own.
        // D2_NOCURSOR=1 (env.txt) drops this overlay. It is OUR marker: a
        // 9-pixel white "+" at the guest cursor, not something the game draws.
        // With it gone, the screen shows exactly what the guest blitted, which
        // is the only way to tell a black guest frame from a hidden one.
        // Revert: delete the option and the `&& !noCursor` term.
        // B8: `D2_NOCURSOR=1` hides the cross; a bare empty value or "1" both
        // count as on, and "0" now turns it off explicitly (before this, the
        // variable's presence was the only signal, so "=0" also hid it).
        static const bool noCursor = []{ const char* e=std::getenv("D2_NOCURSOR");
            return e && !(e[0]=='0' && e[1]==0); }();
        // B9: follow the last NON-NULL handle (wx86_get_hcursor_seen). EMPIRES
        // calls SetCursor(NULL) when it paints its own pointer from
        // INTERFAC.DRS (Ghidra: FUN_004e9800), and this port never composites
        // that sprite, so following the current handle left no pointer at all.
        // The shape is an arrow with a black edge, not the old white cross.
        // 2026-12-10: TWO white arrows on screen, one that followed the left
        // stick and one that stayed put. This block is the second one: it draws
        // at the guest's SYSTEM cursor (wx86_get_cursor), which a
        // message-driven guest never moves -- the port injects WM_MOUSEMOVE, it
        // does not call SetCursorPos. The input tick now draws its own arrow
        // into the shown buffer (d2vita_pointer_at), so this one is a duplicate
        // and is off by default. D2_CURSOR_LEGACY=1 restores it for a guest
        // that gets no pointer_at call.
        static const bool legacyCursor = []{ const char* e=std::getenv("D2_CURSOR_LEGACY");
            return e && e[0]=='1' && e[1]==0; }();
        if (legacyCursor && wx86_get_hcursor_seen() && !g_padst_seen && !noCursor) {
            static bool said=false;
            if(!said){ said=true; d2vita_progress("curseur: fleche dessinee (dernier handle non nul)"); }
            uint32_t ccx=0, ccy=0; wx86_get_cursor(&ccx, &ccy);
            const int px = r.x + (int)((long long)ccx * r.w / (w ? w : 1));
            const int py = r.y + (int)((long long)ccy * r.h / (h ? h : 1));
            // The guest's own pointer sprite (INTERFAC.DRS, painted by
            // FUN_004e9800) is not composited here, so the port draws this
            // marker at the guest cursor. S = 2 makes it 16x24 like a real
            // pointer: at 1x it was an 8x12 speck that was hard to find on
            // the 960x544 panel.
            static const unsigned char kArrow[12] = {
                0x80,0xC0,0xE0,0xF0,0xF8,0xFC,0xFE,0xFF,0xF8,0xDC,0x88,0x00 };
            const int S = 2;
            for (int gy = 0; gy < 12; ++gy)
                for (int gx = 0; gx < 8; ++gx) {
                    if (!(kArrow[gy] & (0x80 >> gx))) continue;
                    for (int sy = 0; sy < S; ++sy)
                        for (int sx = 0; sx < S; ++sx) {
                            const int qx = px + gx*S + sx, qy = py + gy*S + sy;
                            blend_px(dst, SCR_W, SCR_H, qx, qy, 255, 255, 255, 255);
                            blend_px(dst, SCR_W, SCR_H, qx + 1, qy, 0, 0, 0, 255);
                            if (sx == 0 && gx == 0) blend_px(dst, SCR_W, SCR_H, qx - 1, qy, 0, 0, 0, 255);
                        }
                }
        }
        // THE CURSOR MUST BE IN EVERY FRAME. EMPIRES paints no pointer of its
        // own, and the marker used to be drawn only when the stick moved
        // (d2vita_pointer_at, into the buffer just shown), so the next present
        // removed it: the player sees an arrow that blinks. Compositing it here
        // makes it part of each frame and static while the stick is still.
        // D2_AOECURSOR=0 restores the move-only marker; D2_NOCURSOR=1 hides it.
        if (aoe_cursor_on() && port_arrow_needed() && !g_padst_seen && !noCursor && !pointer_hidden() && !g_kb.open) {
            int px = 0, py = 0; game_to_screen((int)g_cx, (int)g_cy, &px, &py);
            draw_port_arrow(dst, px, py);
            g_ptr_ok = 0;      // the saved patch belongs to the frame just replaced
        }
    } else {
    static uint32_t pal32[256];
    if (bpp == 8)
        for (int i = 0; i < 256; ++i) {
            const uint8_t* p = sfr->pal + i * 4;        // B,G,R,0
            pal32[i] = 0xFF000000u | (uint32_t(p[0]) << 16) | (uint32_t(p[1]) << 8) | p[2];
        }
    const uint32_t sx = (uint32_t)((w << 16) / SCR_W);
    const uint32_t sy = (uint32_t)((h << 16) / SCR_H);
    int prev_srcy = -1;
    for (int y = 0; y < SCR_H; ++y) {
        int srcy = (int)((y * sy) >> 16);
        uint32_t* out = dst + (size_t)y * SCR_W;
        if (srcy == prev_srcy) { std::memcpy(out, out - SCR_W, SCR_W * 4); continue; }
        prev_srcy = srcy;
        const uint8_t* row = pixels + (size_t)srcy * w * (bpp / 8);
        uint32_t xacc = 0;
        if (bpp == 8) {
            int x = 0;
            for (; x + 4 <= SCR_W; x += 4) {            // unrolled 4:1
                out[x+0] = pal32[row[xacc >> 16]]; xacc += sx;
                out[x+1] = pal32[row[xacc >> 16]]; xacc += sx;
                out[x+2] = pal32[row[xacc >> 16]]; xacc += sx;
                out[x+3] = pal32[row[xacc >> 16]]; xacc += sx;
            }
            for (; x < SCR_W; ++x, xacc += sx) out[x] = pal32[row[xacc >> 16]];
        } else if (bpp == 32) {
            const uint32_t* r32 = (const uint32_t*)row;
            for (int x = 0; x < SCR_W; ++x, xacc += sx) {
                uint32_t bgr = r32[xacc >> 16];         // DIB is 0x00RRGGBB (BGRA in mem)
                out[x] = 0xFF000000u | ((bgr & 0xFF) << 16) | (bgr & 0xFF00) | ((bgr >> 16) & 0xFF);
            }
        }
    }
    }   // end of the historical path (default)
    // ---- Oracle: both legs saw the SAME input, compare their output
    if (alt) {
        static unsigned long long nCmp = 0, nDiffF = 0, nDiffPx = 0;
        unsigned long long d = 0;
        for (size_t i = 0, n = (size_t)SCR_W * SCR_H; i < n; ++i)
            if (dst[i] != alt[i]) ++d;
        ++nCmp; if (d) { ++nDiffF; nDiffPx += d; }
        // Logged to the progress file: a normal on-screen print is invisible
        // on console. Every 200 frames, plus a verdict on the first divergence.
        if (nCmp <= 3 || (nCmp % 50) == 0 || (d && nDiffF == 1)) {
            char m[160];
            std::snprintf(m, sizeof m,
                "presentcmp: images=%llu divergentes=%llu pixels=%llu (%s)",
                nCmp, nDiffF, nDiffPx, nDiffF ? "DIVERGENCE" : "identique");
            d2vita_progress(m);
        }
    }
    static int fps_en = -1;
    if (fps_en < 0) { const char* e = getenv("D2VITA_FPS"); fps_en = (e && *e && std::strcmp(e, "0") != 0); }   // off by default; D2VITA_FPS=1 to show
    if (fps_en) draw_fps(dst, sfr->fps10);
    bootlines_draw(dst);   // same panel, on the path that actually presents AOE
    help_notice_draw(dst); // WinHelpA notice (see d2vita_help_notice)
    if (g_kb.open) draw_keyboard(dst);
    kb_edit_draw(dst);       // the guest's name box, which its own EDIT never paints
    // Controls-help icon/panel: same gate as the sceGxm overlay path above
    // (d2vita_overlay) — this is the GDI/historical presentation path's own
    // copy, needed so the overlay is visible whichever path is actually
    // presenting the title screen.
    if (d2ch_title_active_cached) d2ch::draw(g_ch, dst, SCR_W, SCR_H);
    // L + Start: capture HERE, not earlier -- the overlays above are part of
    // the picture (the keyboard and the name box are the point of most shots).
    { if (g_shot_pending) { g_shot_pending = 0; g_shot_burst = shot_burst_n();
                            g_src_burst = shot_src_n(); }
      if (g_shot_burst > 0) { --g_shot_burst; shot_write_fb(dst);
          // ...and the buffer the PANEL is showing right now, plus how far the two
          // are apart. The player reports a whole-screen flicker with the map
          // still: this pair says whether the panel ever shows something other
          // than the frame the port just drew.
          const uint32_t* onscr = g_fb[g_cur ^ 1];
          disp_write_fb(onscr);
          { unsigned d = 0;
            if (onscr) for (size_t i = 0; i < (size_t)SCR_W * SCR_H; i += 32)
                           if (dst[i] != onscr[i]) ++d;
            char m[128];
            std::snprintf(m, sizeof m, "capture: dessine/ecran ecart=%u px sur %u", d,
                          (unsigned)(((size_t)SCR_W * SCR_H) / 32));
            d2vita_progress(m); }
          if (g_src_burst > 0) { --g_src_burst; shot_write_src(sfr); } } }
    // D2_CAPTURE=<n>: dump the next n PRESENTED frames, one after the other, as
    // ux0:data/AOE2/shot_<k>.bmp. The player reports a smear while the map
    // scrolls, and a smear is a fact about CONSECUTIVE frames; two manual
    // screenshots (L+Start) can never land on neighbours. The frames written
    // here are exactly what the port drew, overlays included, before the
    // display sees them -- so a difference between two of them is a defect in
    // the picture, and no difference means the defect is in the display path.
    // Bounded to 16 (16 x 1.5 MB = 24 MB on the card). No line in the log:
    // shot_write_fb already logs each file it writes.
    { static const int capN = []{ const char* e = std::getenv("D2_CAPTURE");
                                  int v = e ? std::atoi(e) : 0; return v > 16 ? 16 : (v < 0 ? 0 : v); }();
      static int capDone = 0;
      if (capN > 0 && capDone < capN) { ++capDone; shot_write_fb(dst); } }
    { static const int on = []{ const char* e = std::getenv("D2_FBPAIR");
                                return !(e && e[0] == '0' && e[1] == 0); }();
      if (on) {
          enum { STEP = 32, NS = (SCR_W * SCR_H) / STEP };
          static uint32_t prev[NS];
          static int have = 0;
          const uint32_t* other = g_fb[g_cur ^ 1];
          unsigned dc = 0, dp = 0, k = 0;
          for (size_t i = 0; i < (size_t)SCR_W * SCR_H && k < NS; i += STEP, ++k) {
              const uint32_t v = dst[i];
              if (have) { if (v != prev[k]) ++dc; if (other && v != other[i]) ++dp; }
              prev[k] = v; }
          if (have) { if (dc >= 32) ++g_fbChg; g_fbChgPx += dc; if (dp >= 32) ++g_fbPair; }
          have = 1; }
    }
    SceDisplayFrameBuf fb;
    std::memset(&fb, 0, sizeof fb);
    fb.size        = sizeof fb;
    fb.base        = dst;
    fb.pitch       = SCR_W;
    fb.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    fb.width       = SCR_W;
    fb.height      = SCR_H;
    // CADENCE sample, taken just before the flip.
    {   const unsigned long long nowUs = sceKernelGetProcessTimeWide();
        const int vc = sceDisplayGetVcount();
        ++g_cadN;
        if (vc == g_cadLastVc) {                 // two flips, one display frame
            ++g_cadSameV;
            if (paced == 2) sceDisplayWaitVblankStart();
        }
        if (g_cadLastUs) {
            const unsigned long long g = nowUs - g_cadLastUs;
            g_cadGapSum += g;
            if (g > g_cadGapMax) g_cadGapMax = g;
            if (g < 8000) ++g_cadFast; else if (g > 25000) ++g_cadSlow;
        }
        g_cadLastUs = nowUs; g_cadLastVc = vc; }
    if (paced == 1) sceDisplayWaitVblankStart();
    int rc = sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME);
    static bool logged = false;
    if (!logged) { logged = true;
        char m[64]; std::snprintf(m, sizeof m, "fb: first SetFrameBuf rc=0x%08x", (unsigned)rc);
        d2vita_progress(m); }
    ++g_bl_frames;         // a real game frame: the boot panel starts retiring
    g_cur ^= 1;
    // The whole buffer was just rewritten: the pointer's saved patch is stale.
    g_ptr_fb = nullptr; g_ptr_ok = 0;
}
} // namespace

void d2vita_present(const uint8_t* pixels, int w, int h, int bpp,
                    const uint8_t* palette) {
    if (!g_inited) d2vita_present_init();
    if (!pixels || w <= 0 || h <= 0 || !g_fb[0]) return;
    // Borne du tampon de transit. Elle ETAIT SILENCIEUSE : une image plus
    // grande disparaissait sans une ligne de journal, ce qui se presente comme
    // un ecran noir sans cause. On le dit maintenant, une fois.
    if ((size_t)w * h * (bpp / 8) > sizeof g_slot[0].px) {
        static bool dit = false;
        if (!dit) { dit = true;
            char m[128]; std::snprintf(m, sizeof m,
                "present: IMAGE JETEE %dx%dx%d (%zu o) > tampon %zu o",
                w, h, bpp, (size_t)w * h * (bpp / 8), sizeof g_slot[0].px);
            d2vita_progress(m); }
        return;
    }
    static int g_frames = 0;
    static int g_lastw = 0, g_lasth = 0;
    if (g_frames == 0) { char m[64]; std::snprintf(m, sizeof m, "first frame presented: %dx%d %dbpp", w, h, bpp); d2vita_progress(m);
        // Post-arena budget sample: what the device still has once the arena,
        // the JIT blocks, the newlib heap and the framebuffers are all up =
        // exactly the headroom the arena could still claim (see mem-budget(pre)).
        SceKernelFreeMemorySizeInfo fi; fi.size = sizeof fi;
        int r = sceKernelGetFreeMemorySize(&fi);
        char b[176]; std::snprintf(b, sizeof b, "mem-budget(post-boot) rc=%d user=%d KB cdram=%d KB phycont=%d KB",
                                   r, fi.size_user >> 10, fi.size_cdram >> 10, fi.size_phycont >> 10);
        d2vita_progress(b); }
    if (w != g_lastw || h != g_lasth) {   // resolution change: 800x600 menu -> 640x480 game world
        char m[80]; std::snprintf(m, sizeof m, "resolution -> %dx%d at frame %d", w, h, g_frames); d2vita_progress(m);
        g_lastw = w; g_lasth = h; g_game_w = w; g_game_h = h; inj_set_bounds(w, h);
    }
    ++g_frames;
    if ((g_frames % 500) == 0) {
        char m[288];
        std::snprintf(m, sizeof m,
            "frames presented: %d (vblank=%u chg=%llu px=%llu pair=%llu | "
            "cadence n=%llu samevbl=%llu ecart_moy=%llu us max=%llu us <8ms=%llu >25ms=%llu paced=%d)",
                      g_frames, (unsigned)g_waitN, g_fbChg, g_fbChgPx, g_fbPair,
                      g_cadN, g_cadSameV, g_cadN ? g_cadGapSum / g_cadN : 0,
                      g_cadGapMax, g_cadFast, g_cadSlow, present_paced());
        d2vita_progress(m);
        g_fbChg = g_fbChgPx = g_fbPair = 0;
        g_cadN = g_cadSameV = g_cadGapSum = g_cadGapMax = g_cadFast = g_cadSlow = 0; }

    // Rolling GAME fps (producer side: one call per guest frame).
    static uint64_t t_last = 0; static int n = 0; static int fps10 = 0;
    if (++n >= 32) {
        uint64_t t = sceKernelGetProcessTimeWide();       // µs
        if (t_last) fps10 = (int)((uint64_t)n * 10000000ull / (t - t_last));
        t_last = t; n = 0;
    }

    // Pipelined path (D2_PRESENTTHREAD=<core>): takes priority over the
    // historical async path, which isn't even armed when this one is. Falls
    // back to SYNCHRONOUS if the bounded wait expires ("expire=" counter) —
    // the game must never freeze behind the presenter; this is an emergency
    // path, and slot 0 gets reused under the assumed-stuck consumer.
    if (g_pt_run && pt_publish(pixels, w, h, bpp, palette, fps10)) return;
    if (g_thread_run) {
        // Async: stage into the slot the consumer is NOT reading and publish.
        // If the thread is still busy (g_pending), drop this frame (last-wins
        // display; game state unaffected).
        if (g_pending) return;
        int wslot = 1 - g_pub;
        PresentSlot* sl = &g_slot[wslot];
        // The palette is ALWAYS copied here (1 KB): out of the race, for free.
        if (bpp == 8 && palette) std::memcpy(sl->pal, palette, 1024);
        if (g_zc) sl->src = pixels;                                    // publish: (ptr,w,h,bpp,pal)
        else { std::memcpy(sl->px, pixels, (size_t)w * h * (bpp / 8)); sl->src = sl->px; }
        sl->w = w; sl->h = h; sl->bpp = bpp; sl->fps10 = fps10;
        g_pub = wslot;
        g_pending = 1;
        // Clear a LEFTOVER copy token: if a previous frame's wait expired,
        // the consumer's signal arrived afterward, and the semaphore's count
        // would make the next wait return instantly — a handshake that no
        // longer means anything.
        if (g_zc == 2 && g_sema_copied >= 0)
            while (sceKernelPollSema(g_sema_copied, 1) >= 0) {}
        sceKernelSignalSema(g_sema, 1);
        // Mode 2: wait for the copy (done on USER_2) before returning control
        // to the game, which overwrites the DIB as soon as StretchBlt
        // returns. BOUNDED wait: a stuck presentation thread must never
        // freeze the game.
        if (g_zc == 2 && g_sema_copied >= 0) {
            SceUInt to = 50000;   // 50 ms
            if (sceKernelWaitSema(g_sema_copied, 1, &to) < 0) {
                static bool warned = false;
                if (!warned) { warned = true;
                    d2vita_progress("present: attente de recopie EXPIREE (image possiblement dechiree)"); }
            }
        }
        return;
    }
    // Synchronous fallback.
    PresentSlot* sl = &g_slot[0];
    std::memcpy(sl->px, pixels, (size_t)w * h * (bpp / 8));
    if (bpp == 8 && palette) std::memcpy(sl->pal, palette, 1024);
    sl->w = w; sl->h = h; sl->bpp = bpp; sl->fps10 = fps10; sl->src = sl->px;
    do_scale_and_flip(sl);
}

// Re-show the frame that is already published, unchanged. The port draws its
// own overlays (the on-screen keyboard) inside do_scale_and_flip, and ONLY a
// guest present calls that function. EMPIRES presents when it decides to: the
// 2026-12-10 14:05 run opened the New Player name field at 87 s (edit child
// created, hourglass cursor, `clavier: ouverture automatique`) and then
// presented nothing for the next 40 s, so the keyboard existed in the port's
// state and was never drawn. The player saw a yellow button and no way to type.
// The frame is re-presented as-is from the slot the consumer is NOT writing,
// so this is a copy of the SAME pixels plus the overlays.
int d2vita_repaint_last() {
    if (!g_inited || g_pending) return 0;          // a real frame is in flight
    const int i = g_pub;
    const PresentSlot* s = &g_slot[i];
    if (!s->w || !s->h || !s->bpp) return 0;
    d2vita_present(s->px, s->w, s->h, s->bpp, s->pal);
    return 1;
}

namespace {
const volatile unsigned long long* g_wd_pump = nullptr;
const volatile int* g_wd_frames = nullptr;
const volatile unsigned long long* g_wd_reads = nullptr;
const volatile unsigned int* g_wd_eip = nullptr;
const volatile unsigned long long* g_wd_sw = nullptr;
const volatile unsigned long long* g_wd_io = nullptr;   // cumulative file-I/O µs
const volatile unsigned long long* g_wd_jit = nullptr;  // cumulative FillBlock ns
const volatile unsigned int* g_wd_jitn = nullptr;       // FillBlock count
// Anti-starvation net (native only — null under coop, fam= field absent).
const volatile unsigned int* g_wd_famd = nullptr;       // heartbeat detections
const volatile unsigned int* g_wd_famn = nullptr;       // naps taken at seams
} // namespace
// jit-time breakdown: icache-sync share of FillBlock, and fills that failed
// (AllocDynarecMap OOM → block retranslated every visit = silent storm).
extern "C" uint64_t dyn86_sync_us;
extern "C" uint32_t dyn86_fill_fail;
// JIT pool occupancy (mman_vita.c). On the heartbeat because nothing ever
// evicts a translated block: the pool only grows, saturation is reached about
// 20 min into a session, and the first block that cannot be translated after
// that kills the guest thread. fail= only moves once that is already
// happening, and on every 0.1.6 report it moved inside the watchdog's own 10 s
// blind window -- too late to be evidence of anything. jitp= shows it coming.
extern "C" unsigned int dyn86_jitpool_size, dyn86_jitpool_used;
extern "C" uint32_t d2rt_va_used_mb(void);              // VA-arena occupancy (B3 growth curve)
extern "C" uint32_t d2rt_va_peak_mb(void);              // et son point haut (rt_boot.cpp)
extern "C" void d2rt_va_stats(uint32_t*, uint32_t*, uint32_t*, uint32_t*, uint32_t*);   // reserves/releases VA
extern "C" uint32_t d2rt_heap_used_mb(void);            // guest heap occupancy / its ceiling: the
extern "C" uint32_t d2rt_heap_size_mb(void);            // region whose refusal is a Halt 904
extern "C" unsigned long long d2rt_hot_stat(int);      // native-port counters
extern "C" uint32_t d2rt_sprite_cache_kb(int which);   // D2's own sprite-cache accounting
extern "C" unsigned long long d2rt_cs_stat(int k);     // critical sections served intrinsically
extern "C" unsigned long long d2rt_fastsync_stat(int k);   // D2_FASTSYNC: served lock-free (cs_intrinsic.cpp)
extern "C" int d2rt_natprof;                            // D2_NATPROF: time per trap slot (bridge.cpp)
extern "C" int d2rt_natprof_lines(char* out, unsigned n, int topk);
// "audio:" line of the 10s window. On Vita a printf proves nothing, and the
// final report never arrives when a run ends via MAXFRAMES: this is the
// ONLY channel that says whether audio is running, whether it's starving the
// driver, and whether the native decoder is armed. Silent when D2_SON isn't
// armed, since a permanent zero would look like a dead counter.
namespace d2rt { namespace dsound { int stat_line(char* out, unsigned n); int diag_line(char* out, unsigned n); } }
extern "C" uint32_t dyn86_unal_stat(int k);            // UNAL: 64-bit x87 "parity" accesses (0=total, 1=unaligned, 2=last address, 3=site)
// Translator expansion, published as the run goes (the "emis:" line). A
// proof counter printed only in the final report is useless: on console
// that final report never arrives when a run ends via MAXFRAMES, so the log
// just stops at the last 10s window. Anything that must be readable on
// target has to go through the window instead.
extern "C" {
    extern unsigned long long dyn86_emit_arm_bytes, dyn86_emit_x86_bytes, dyn86_emit_blocks;
    // fastmmu: the base ADD ahead of every guest memory access. Two
    // switches, two tallies, counted at TRANSLATION time (pass 3).
    extern int dyn86_mmufold, dyn86_mmustack;
    extern unsigned long dyn86_mmu_folds, dyn86_mmu_sites, dyn86_mmu_foldable;
    extern unsigned long dyn86_mmu_st_heads, dyn86_mmu_st_links;
    extern unsigned long dyn86_mmu_st_pop, dyn86_mmu_st_push;
    extern unsigned long dyn86_mmu_st_rej_pos, dyn86_mmu_st_rej_pred;
    extern unsigned long dyn86_mmu_st_rej_kind;
    // memintrin (D2_MEMINTRIN): EXECUTION counters for the native helper, not
    // translated sites. Declared here rather than by including
    // dyn86_memintrin.h, since that header pulls in regs.h /
    // x86emu_private.h, outside the platform layer's include path.
    extern int dyn86_memintrin;
    // `appels` is served+fb: the dedicated counter cost a 64-bit
    // read-modify-write per call for a number that is a sum of two others.
    extern unsigned long long dyn86_mi_cpy_served,
                              dyn86_mi_cpy_fb,    dyn86_mi_cpy_bytes;
    extern unsigned long long dyn86_mi_set_served,
                              dyn86_mi_set_fb,    dyn86_mi_set_bytes;
    extern unsigned long long dyn86_mi_rej[4];
    // D2_MEMINTRIN=3: calls served by the INLINE sequence never reach the
    // helper, so they are in NONE of the counters above. What says the
    // mechanism is armed is the number of sequences emitted.
    extern unsigned long long dyn86_mi_fast_blocks, dyn86_mi_fc_n, dyn86_mi_fc_bad;
    // Generic native intrinsics (src/dynarec86/dyn86_intrin.h) + the D2-target
    // cross-oracle (src/runtime/d2_intrin_114.cpp).
    extern int dyn86_nopend;
    extern unsigned long dyn86_nopend_dropped, dyn86_nopend_kept;
    extern int dyn86_intrin_on;
    int dyn86_intrin_report(char* out, unsigned cap);
    extern unsigned long long d2_proj_ver_n, d2_proj_ver_bad, d2_proj_ver_skip;
    int d2_intrin_verify_line(char* out, unsigned cap);   // d2_intrin_114.cpp: lut/lgrid/lfill oracle
}
extern "C" size_t d2rt_box86_custommalloc_kb(void);   // custommem.c: box86 allocation categories
extern "C" size_t d2rt_box86_jmptbl_kb(void);
extern "C" unsigned int dyn86_jitpool_size, dyn86_jitpool_used;   // JIT pool (mman_vita.c)
extern "C" uint32_t dyn86_vita_smc_faults(void), dyn86_vita_fault_records(void);   // kubridge fault handler (fault_vita.c)
extern "C" uint32_t dyn86_vita_mprotect_calls;                      // real mprotect calls (mman_vita.c)
extern "C" unsigned int dyn86_jit_cur, dyn86_rw_cur;   // live JIT/RW memblock bytes (mman_vita)
// Refus du tas de METADONNEES de box86 (dynablock.c). Publie ici parce que
// c'est le seul poste memoire encore demande au noyau en pleine partie :
// tant qu'il ne figurait nulle part, un refus se lisait comme un crash sans
// cause (hfault_sys|SceLibKernel|0x120) au lieu d'un manque de RAM.
extern "C" unsigned int dyn86_meta_allocfail;
// Piscine RW des metadonnees de box86 (mman_vita.c). Publiee parce que
// c'est la seule facon de voir, sur une console qui n'est pas la mienne,
// si la reserve a bien ete prise et en quelle partition.
extern "C" unsigned int dyn86_rwpool_size, dyn86_rwpool_used;
// Optional per-guest-thread dump, registered by rt_boot once the scheduler
// exists; called from the watchdog when the frame counter stalls.
void (*d2vita_wd_threads)(void) = nullptr;
// Hot-address profiling, triggered BY THE WATCHDOG. The remote command
// channel (D2CMDFILE) stops responding after a few dozen actions, so relying
// on it to request profiling makes the tool unusable exactly when it's
// needed. The watchdog always keeps running, so it triggers this instead —
// useful when the game loops silently in its own code with no network calls
// left to observe, and only the hot address can name the loop.
void (*d2vita_wd_eipdump)(void) = nullptr;
// "gil=" field of the alive: line (GIL observability). Registered by rt_boot
// ONLY under the native backend: null under coop, so the field is ABSENT
// from the line — same discipline as fam=, never a misleading zero. Returns
// the number of bytes written (0 = nothing to report).
int (*d2vita_wd_gil)(char*, unsigned) = nullptr;
// Main thread's EXECUTED-BLOCK counter (Cpu::thread_emu_blocks), registered by
// rt_boot next to the GIL field. Monotone: it moves as soon as the guest runs
// any translated code, shim or not. The 5 s stall dump reads it to separate
// "spinning in guest code" (counter moves) from "stuck inside a shim, or
// blocked" (counter frozen) -- a distinction EIP alone cannot make, because a
// guest loop inside an ALREADY-translated block prints nothing at all (no new
// "dyna: PROLOG" line), so the log simply stops.
unsigned (*d2vita_wd_blocks)(void) = nullptr;
// Guest ESP pointer (Cpu::sp_ptr), published by d2vita_watchdog_start.
static const unsigned* g_wd_sp = nullptr;
// "run=<id>:<state>:<blocks>[,...]" field of the alive: line — PER-RUNNER
// liveness (sched_native.h). Same discipline as gil= and fam=: registered by
// rt_boot only under the native backend, null under coop so the field is
// ABSENT, never a misleading zero. This is the field that distinguishes
// STARVATION (at least one counter moves between alive: lines) from
// EVERYTHING STOPPED (none move) — the R/B/P state published alongside it
// then separates a healthy wait (B) from a deadlock.
int (*d2vita_wd_run)(char*, unsigned) = nullptr;
extern "C" { extern uint32_t d2rt_timeprof_base; }   // guest module base (cpu_box86.cpp)
// Timestamped ring buffer for the time sampler.
// A profile averaged over the full 10s window can't answer this: catastrophic
// frames are only 12% of the count and their signature is drowned out by the
// 88% that are fine — a design flaw, not a limitation of the instrument. So
// samples are kept WITH their timestamp, and rt_boot retroactively keeps only
// the ones that fall inside a frame that exceeded the threshold.
extern "C" {
    extern volatile uint32_t dyn86_blksamp_ip;        // D2_BLKSAMP flavour (engine, dyn86.c)
    extern const int dyn86_blksamp_built;
    // DBGetBlock counters (engine, dynablock.c): always defined, counted only
    // in the D2_BLKSAMP flavour.
    extern volatile unsigned long long dyn86_dbg_calls, dyn86_dbg_tests, dyn86_dbg_hashb, dyn86_dbg_inval, dyn86_dbg_always;
    extern volatile uint32_t d2rt_frame_now;          // frame_profile.cpp (needs WX86_FRAMEPROF)
    const char* wx86_slot_tag(uint32_t idx);          // engine, bridge.cpp
    volatile uint32_t d2rt_ts_w = 0;                  // write index
    uint64_t d2rt_ts_t[4096];                         // timestamp (us)
    uint32_t d2rt_ts_ip[4096];                        // guest EIP
}
namespace {
// Clean watchdog shutdown. Without it, the watchdog keeps running while the
// process tears down: the main thread is already parked in the kernel after
// ExitProcess, and the watchdog still touches pointers whose backing state
// has disappeared -> fault, producing a core dump on every normal exit.
// These "exit-time" dumps are indistinguishable from real crashes — an
// instrument that cries wolf on a clean exit is as costly as a silent one.
volatile bool g_wd_stop = false;


// Time-based sampler (D2_TIMESAMP). The existing sampler (D2_LAGWATCH) reads
// the guest EIP at EVERY block entry: a long block and a short block count
// the same, so its percentages are NOT percentages of time. This sampler
// instead reads at a FIXED CLOCK INTERVAL from a dedicated thread, so every
// sample represents equal time and the resulting shares are genuine time
// shares.
volatile bool g_ts_stop = false;
// ---- D2_BLKSAMP: whole-window block profile, dumped once ------------------
// The 10 s top-8 above cannot rank functions: a function is spread over tens
// of blocks. Here every sample between frames D2_TIMESAMP_FROM and
// D2_TIMESAMP_TO (default: the Act V patrol window, 2800-5700) goes into one
// table, dumped in full at the end as "blksamp:" lines (rva=n, or
// S<slot>=n for time inside a shim). tools/bancs/blksamp_fonctions.py folds
// blocks into their enclosing functions offline.
struct BsEnt { unsigned ip, n; };
static BsEnt  g_bs[16384];
static unsigned g_bsFrom = 2800, g_bsTo = 5700, g_bsState = 0;   // 0 before, 1 counting, 2 dumped
static unsigned long long g_bsTot = 0, g_bsDrop = 0, g_bsIdle = 0;
static void bs_note(unsigned ip) {
    const unsigned fr = d2rt_frame_now;
    if (g_bsState == 0) { if (fr < g_bsFrom) return; g_bsState = 1; }
    if (g_bsState == 2) return;
    if (fr > g_bsTo) {
        g_bsState = 2;
        char m[1000]; int w = std::snprintf(m, sizeof m,
            "blksamp: fenetre f%u-f%u echantillons=%llu vides=%llu perdus=%llu base=%x",
            g_bsFrom, g_bsTo, g_bsTot, g_bsIdle, g_bsDrop, d2rt_timeprof_base);
        d2vita_progress(m);
        w = std::snprintf(m, sizeof m, "blk:"); int k = 0;
        for (unsigned i = 0; i < 16384; ++i) {
            const BsEnt& e = g_bs[i]; if (!e.ip) continue;
            if ((e.ip & 0xFFFF0000u) == 0xFFFD0000u) {
                // ENGINE stage of a trap round trip (cpu_box86.cpp BLKSAMP_STAGE).
                w += std::snprintf(m + w, sizeof m - w, " E%u=%u", e.ip & 0xFFFFu, e.n);
            } else if ((e.ip & 0xFFFF0000u) == 0xFFFE0000u) {
                // A native port's PHASE marker (e.g. native_f3_114.cpp PH()).
                w += std::snprintf(m + w, sizeof m - w, " P%u=%u", e.ip & 0xFFFFu, e.n);
            } else if ((e.ip & 0xFFFF0000u) == 0xFFFF0000u) {
                const char* t = wx86_slot_tag(e.ip & 0xFFFFu); const char* b = t ? std::strchr(t, '!') : nullptr;
                w += std::snprintf(m + w, sizeof m - w, " S%s=%u", b ? b + 1 : (t ? t : "?"), e.n);
            } else if (d2rt::trapcnt::base && e.ip >= d2rt::trapcnt::base && e.ip < d2rt::trapcnt::base + (d2rt::trapcnt::kMax << 4)) {
                // A translated block AT a trap slot: the dispatch into the
                // Bridge before the shim body starts, or an intrinsic served
                // inline (it never enters the Bridge, so never sets S<slot>).
                const char* t = wx86_slot_tag((e.ip - d2rt::trapcnt::base) >> 4); const char* b = t ? std::strchr(t, '!') : nullptr;
                w += std::snprintf(m + w, sizeof m - w, " T%s=%u", b ? b + 1 : (t ? t : "?"), e.n);
            } else w += std::snprintf(m + w, sizeof m - w, " %x=%u", e.ip - d2rt_timeprof_base, e.n);
            if (++k == 40 || w > 900) { d2vita_progress(m); w = std::snprintf(m, sizeof m, "blk:"); k = 0; }
        }
        if (k) d2vita_progress(m);
        d2vita_progress("blksamp: fin");
        return;
    }
    ++g_bsTot;
    if (!ip) { ++g_bsIdle; return; }
    unsigned h = (ip * 2654435761u) >> 18, i = 0;
    for (; i < 64; ++i) { BsEnt& t = g_bs[(h + i) & 16383];
        if (t.ip == ip) { ++t.n; return; }
        if (!t.ip) { t.ip = ip; t.n = 1; return; } }
    ++g_bsDrop;
}
int timesamp_thread(SceSize, void*) {
    if (const char* e = std::getenv("D2_TIMESAMP_FROM")) g_bsFrom = (unsigned)std::atoi(e);
    if (const char* e = std::getenv("D2_TIMESAMP_TO"))   g_bsTo   = (unsigned)std::atoi(e);
    const char* e = std::getenv("D2_TIMESAMP");
    const unsigned per_us = (e && *e && *e != '0') ? (unsigned)std::atoi(e) : 0;
    if (!per_us) return 0;
    d2vita_pin_self(d2vita_core_mask(1), nullptr);
    struct Ent { unsigned eip, n; };
    static Ent tab[512];
    unsigned long long total = 0, nul = 0;
    uint64_t t_pub = sceKernelGetProcessTimeWide();
    while (!g_ts_stop) {
        sceKernelDelayThread(per_us);
        // Block flavour (-DD2_BLKSAMP): the word written at every block entry
        // and at every shim entry — the code running NOW. Otherwise the emu's
        // EIP, only refreshed at dispatcher exits (biased, audit §4).
        const unsigned ip = dyn86_blksamp_built ? (unsigned)dyn86_blksamp_ip : (g_wd_eip ? *g_wd_eip : 0u);
        if (dyn86_blksamp_built) bs_note(ip);
        { const uint32_t w = d2rt_ts_w & 4095u;
          d2rt_ts_t[w] = sceKernelGetProcessTimeWide(); d2rt_ts_ip[w] = ip;
          d2rt_ts_w = d2rt_ts_w + 1; }
        ++total;
        if (!ip) { ++nul; }
        else {
            unsigned h = (ip * 2654435761u) >> 23, i = 0;
            for (; i < 512; ++i) { Ent& t = tab[(h + i) & 511];
                if (t.eip == ip) { ++t.n; break; }
                if (!t.eip)      { t.eip = ip; t.n = 1; break; } }
        }
        const uint64_t now = sceKernelGetProcessTimeWide();
        if (now - t_pub < 10000000ull) continue;
        t_pub = now;
        int idx[8]; unsigned best[8] = {0};
        for (int k = 0; k < 8; ++k) { idx[k] = -1;
            for (int i = 0; i < 512; ++i) { bool used = false;
                for (int j = 0; j < k; ++j) if (idx[j] == i) used = true;
                if (!used && tab[i].eip && tab[i].n > best[k]) { best[k] = tab[i].n; idx[k] = i; } } }
        char m[400]; int w = 0;
        w += std::snprintf(m + w, sizeof m - w,
                "temps/eip(10s): echantillons=%llu (vides=%llu%%) ",
                total, total ? nul * 100 / total : 0);
        for (int k = 0; k < 8 && idx[k] >= 0; ++k) {
            const Ent& t = tab[idx[k]];
            const unsigned rva = t.eip - d2rt_timeprof_base;
            w += std::snprintf(m + w, (size_t)w < sizeof m ? sizeof m - w : 0,
                    "%s%x=%u%%", k ? " " : "", rva, total ? (unsigned)(t.n * 100 / total) : 0u);
        }
        d2vita_progress(m);
        for (int i = 0; i < 512; ++i) tab[i] = Ent{};
        total = nul = 0;
    }
    return 0;
}
// ===========================================================================
//  5 s STALL DUMP (D2_STALLWATCH)
// ===========================================================================
// Why a second thread and not the watchdog: the alive: line is a 10 s period,
// so a freeze at 25 s stays invisible until 30 s. This sampler runs every
// 250 ms, keeps the last 8 EIP samples, and when the three liveness counters
// (message pump, frames, reads) have NOT moved for 5 s writes ONE line naming
// where the guest is. Bounded to 8 lines: a permanent hang must not flood a
// log that still has to be pulled off the console.
//
// What the line means (the only honest reading of it):
//   blocs= moves  -> the guest IS executing translated code: a spin loop, and
//                    eip= is the loop's address.
//   blocs= frozen -> the guest is not running translated code at all: inside a
//                    shim (shim= names it) or blocked/waiting.
//   gil=tenu with a static acq= freezes the holder; a rising acq= means the
//   GIL is still being taken and released.
// Dedicated sink, WITHOUT the shared progress mutex. wx86_vita_progress()
// serialises every line of the port on g_progress_mx; if a thread died (or
// blocked) while holding it, the watchdog's lines, the dynarec's
// "dyna: PROLOG" lines and this probe's would ALL stop at once -- the log
// would end exactly like a frozen guest. This file cannot be silenced that
// way, so its absence is a fact and not an artefact of the observer.
static void stall_publish(const char* line) {
    if (FILE* f = std::fopen("ux0:data/AOE2/stall.txt", "a")) {
        unsigned s = (unsigned)(d2vita_now_ms() / 1000ull);
        std::fprintf(f, "[%4us] %s\n", s, line);
        std::fclose(f);   // closed per line: nothing left in a buffer
    }
    d2vita_progress(line);   // and into boot_progress.txt when its lock is free
}

int stall_thread(SceSize, void*) {
    { unsigned relu = 0; const int m = d2vita_core_mask(1); const int rc = d2vita_pin_self(m, &relu);
      if (rc < 0) { char s[112];
        std::snprintf(s, sizeof s, "blocage: epinglage masque=0x%x rc=0x%08x (sonde possiblement captive)", (unsigned)m, (unsigned)rc);
        d2vita_progress(s); } }
    unsigned samples[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    static const char* sampShim[8] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};   // TEMP diag, see echant
    unsigned sn = 0;
    unsigned long long lastPump = ~0ull, lastReads = ~0ull;
    int lastFrames = -2, printed = 0;
    unsigned still_ms = 0;
    while (!g_wd_stop) {
        sceKernelDelayThread(250000);   // 250 ms: 4 wakes/s, measured negligible
        if (g_wd_stop) break;
        const unsigned eip = g_wd_eip ? *g_wd_eip : 0u;
        samples[sn & 7u] = eip; ++sn;
        // TEMP diag: which host shim, if any, the thread was inside at this
        // sample. A sample taken in a shim that should last microseconds proves
        // the WALL time is on our side of the boundary, not in the guest code.
        { d2rt::gil::Probe p3; d2rt::gil::probe(&p3);
          sampShim[(sn - 1u) & 7u] = p3.in_shim ? p3.shim : nullptr; }
        const unsigned long long pump  = g_wd_pump  ? *g_wd_pump  : 0ull;
        const int                frames = g_wd_frames ? *g_wd_frames : -1;
        const unsigned long long reads = g_wd_reads ? *g_wd_reads : 0ull;
        const unsigned long long blocks = d2vita_wd_blocks ? d2vita_wd_blocks() : ~0ull;
        if (pump == lastPump && frames == lastFrames && reads == lastReads) {
            still_ms += 250;
            // 8 full lines for the FIRST 8 stalls (boot, where the reason is
            // usually a long load), then one compact line every 30 s. The flat
            // 8-line budget was spent at 50 s on 2026-12-10, so the stall that
            // mattered -- 57 s with pompe=0 and images=0 after a single click,
            // the "Random Map does nothing" symptom -- left no probe line at
            // all in boot_progress.txt or stall.txt.
            if (still_ms >= 5000 && (printed < 8 || still_ms >= 30000)) {
                ++printed;
                d2rt::gil::Probe p; d2rt::gil::probe(&p);
                char line[420]; int w = 0;
                char bl[16];
                if (blocks == 0xFFFFFFFFull) std::snprintf(bl, sizeof bl, "?");
                else                        std::snprintf(bl, sizeof bl, "%llu", blocks);
                w += std::snprintf(line + w, sizeof line - (size_t)w,
                     "blocage(%us): eip=%08x esp=%08x pompe=%llu images=%d lectures=%llu blocs=%s",
                     still_ms / 1000u, eip, g_wd_sp ? *g_wd_sp : 0u, pump, frames, reads, bl);
                // Name the guest routine the sample landed in, for the blocks the
                // Ghidra dive identified (docs/ghidra_aoe_deepdive.md). Guest
                // address = g_d2base + RVA (Ghidra VA - 0x00400000):
                //   FUN_0051b1d0, edge-scroll band
                if (w < (int)sizeof line - 40) {
                    const char* zone = nullptr;
                    if (g_d2base && eip >= g_d2base + 0x11b1d0u && eip <= g_d2base + 0x11b4c9u) zone = " zone=defilement";
                    if (zone) w += std::snprintf(line + w, sizeof line - (size_t)w, "%s", zone);
                }
                if (w < (int)sizeof line - 96)
                    w += std::snprintf(line + w, sizeof line - (size_t)w,
                         " gil=%s acq=%u%s", p.held ? "tenu" : "libre", p.acq,
                         p.in_shim ? " dans-un-shim" : "");
                if (p.in_shim && p.shim && w < (int)sizeof line - 80)
                    w += std::snprintf(line + w, sizeof line - (size_t)w, " shim=%s", p.shim);
                if (w < (int)sizeof line - 96)
                    w += std::snprintf(line + w, sizeof line - (size_t)w, " | 8 echantillons EIP:");
                for (unsigned k = 0; k < 8 && w < (int)sizeof line - 12; ++k)
                    w += std::snprintf(line + w, sizeof line - (size_t)w, " %x", samples[(sn - 1u + k) & 7u]);
                stall_publish(line);
                still_ms = 0;   // next report 5 s later, until the 8-line bound
            }
        } else {
            still_ms = 0; lastPump = pump; lastFrames = frames; lastReads = reads;
        }
        // TEMP diag (delete with the edit): the 2026-12-12 in-game run reached
        // 0.2 image/s with c0 only ~30% busy, and the shims reported Sleep n=0
        // and WFSO n=0, so the guest neither spins in the pump nor sleeps in one
        // of ours. The stall line above cannot answer that in-game: any Peek
        // resets it. This line asks every 5 s regardless: `blocs` is the guest's
        // executed-block counter, so a rising value means slow guest code and a
        // flat value means the thread was not running at all. The 8 EIP samples
        // (one per 250 ms) name the code in both cases. 24 lines, then silent.
        { static unsigned tick = 0, lines = 0; static unsigned long long prevB = 0;
          if (++tick >= 20u && lines < 300u) { tick = 0; ++lines;
              char l2[480]; int o2 = 0; char bl2[16];
              if (blocks == 0xFFFFFFFFull) std::snprintf(bl2, sizeof bl2, "?");
              else                        std::snprintf(bl2, sizeof bl2, "%llu", blocks);
              // +N blocks in this 5 s window: rising = guest code runs, flat = it does not.
              const unsigned long long db = (blocks != 0xFFFFFFFFull && prevB && blocks > prevB) ? blocks - prevB : 0ull;
              if (blocks != 0xFFFFFFFFull) prevB = blocks;
              // Most frequent host shim among the 8 samples above.
              const char* top = nullptr; unsigned topn = 0;
              for (unsigned k = 0; k < 8; ++k) { const char* s = sampShim[(sn - 1u + k) & 7u];
                  if (!s) continue; unsigned m = 0;
                  for (unsigned j = 0; j < 8; ++j) if (sampShim[(sn - 1u + j) & 7u] == s) ++m;
                  if (m > topn) { topn = m; top = s; } }
              o2 += std::snprintf(l2 + o2, sizeof l2 - (size_t)o2,
                     "echant(5s): blocs=%s (+%llu) pompe=%llu images=%d lectures=%llu",
                     bl2, db, pump, frames, reads);
              if (top) o2 += std::snprintf(l2 + o2, sizeof l2 - (size_t)o2, " shim=%s x%u", top, topn);
              o2 += std::snprintf(l2 + o2, sizeof l2 - (size_t)o2, " | 8 EIP:");
              for (unsigned k = 0; k < 8 && o2 < (int)sizeof l2 - 12; ++k)
                  o2 += std::snprintf(l2 + o2, sizeof l2 - (size_t)o2, " %x", samples[(sn - 1u + k) & 7u]);
              stall_publish(l2); } }
    }
    return 0;
}
int watchdog_thread(SceSize, void*) {
    { unsigned relu = 0; const int m = d2vita_core_mask(1); const int rc = d2vita_pin_self(m, &relu);
      char s[112]; std::snprintf(s, sizeof s, "watchdog: auto-epinglage masque=0x%x rc=0x%08x relu=0x%x", (unsigned)m, (unsigned)rc, relu);
      d2vita_progress(s); }
    // Self-reported liveness (same pattern as the anti-starvation net,
    // extended to the watchdog): FIRST action, before the first 10s period.
    // Printed BY the thread itself, this line is proof it's running; its
    // ABSENCE from a post-mortem boot_progress says "watchdog never
    // scheduled" without waiting 10s or guessing. The priority read back is
    // informational (0x10000100 resolved).
    { char m[112];
      std::snprintf(m, sizeof m, "watchdog: arme (USER_%d createur [D2_COEURS], prio relue=%d)",
                    d2vita_core_mask(1) == SCE_KERNEL_CPU_MASK_USER_0 ? 0
                      : d2vita_core_mask(1) == SCE_KERNEL_CPU_MASK_USER_1 ? 1 : 2,
                    sceKernelGetThreadCurrentPriority());
      d2vita_progress(m); }
    // 10s period: freeze attribution needs finer windows than the 30s liveness
    // heartbeat (deltas between lines = where the stall time went).
    for (;;) {
        if (g_wd_stop) { d2vita_progress("watchdog: arret demande, fil termine"); return 0; }
        // Blind window: a native fault cuts the log off sharply — everything
        // since the last period is lost. Under D2_HALTWATCH (diagnostic runs
        // only) this tightens to 2 s: five times more log lines, but a blind
        // window five times shorter. Outside diagnostics it stays at 10 s —
        // file writes were the family of cost that made D2_NETWATCH expensive,
        // and this isn't multiplied during normal play.
        static const unsigned periode_us =
            getenv("D2_HALTWATCH") ? 2u * 1000u * 1000u : 10u * 1000u * 1000u;
        sceKernelDelayThread(periode_us);
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);   // no idle dim/suspend mid-game
        char m[512];   // + champs fam=/gil=/run= (run= : 10 runners x <id>:<etat>:<blocs>)
        std::snprintf(m, sizeof m, "alive: pump=%llu frames=%d reads=%llu eip=%08x sw=%llu io=%llums jit=%llums n=%u sync=%llums fail=%u jitp=%u/%uMB heap=%u/%uMB va=%u/%uMB spr=%u/%uMB cel=%u/%uKB big=%u jm=%uMB",
                      g_wd_pump ? (unsigned long long)*g_wd_pump : 0ull,
                      g_wd_frames ? *g_wd_frames : -1,
                      g_wd_reads ? (unsigned long long)*g_wd_reads : 0ull,
                      g_wd_eip ? *g_wd_eip : 0u,
                      g_wd_sw ? (unsigned long long)*g_wd_sw : 0ull,
                      g_wd_io ? (unsigned long long)(*g_wd_io / 1000ull) : 0ull,
                      g_wd_jit ? (unsigned long long)(*g_wd_jit / 1000000ull) : 0ull,
                      g_wd_jitn ? *g_wd_jitn : 0u,
                      (unsigned long long)(dyn86_sync_us / 1000ull),
                      dyn86_fill_fail,
                      dyn86_jitpool_used >> 20, dyn86_jitpool_size >> 20,
                      // heap=<used>/<ceiling> MB: usage against the hard
                      // ceiling (unlike va=, whose second figure is the
                      // session peak). The only other place this number
                      // shows is crash.log's ALLOC FAIL — after the Halt.
                      d2rt_heap_used_mb(), d2rt_heap_size_mb(),
                      d2rt_va_used_mb(), d2rt_va_peak_mb(),
                      d2rt_sprite_cache_kb(0) >> 10, d2rt_sprite_cache_kb(1) >> 10,
                      // cel=<usage>/<ceiling> KB: the CelData cache, hard-capped
                      // at 512,000 bytes — the only cache in the game that
                      // can saturate.
                      d2rt_sprite_cache_kb(4), d2rt_sprite_cache_kb(2),
                      d2rt_sprite_cache_kb(3), (dyn86_jit_cur + dyn86_rw_cur) >> 20);
        // VA reserve/release traffic (res=/rel=) + missed releases (miss=):
        // tells a reservation-charged growth (SmartHeap reserving 64 KiB
        // blocks that never come back) apart from a real resident need. The
        // second figure of each pair is MiB.
        {
            uint32_t rn=0,rmb=0,fn=0,fmb=0,mn=0; d2rt_va_stats(&rn,&rmb,&fn,&fmb,&mn);
            size_t l=std::strlen(m);
            std::snprintf(m+l,sizeof m-l," vaR=%u/%uMB vaF=%u/%uMB vaM=%u",rn,rmb,fn,fmb,mn);
        }
        // fam=<detections>/<naps> field: only when the native backend has
        // passed its pointers — absent under coop.
        if (g_wd_famd) {
            size_t l = std::strlen(m);
            std::snprintf(m + l, sizeof m - l, " fam=%u/%u",
                          *g_wd_famd, g_wd_famn ? *g_wd_famn : 0u);
        }
        // gil=<holder>/>=<ms>/acq=<n>[ in=<shim>] field: native only. ">="
        // because the age is DERIVED from two watchdog samples — at most one
        // period less than reality, never more. gil=- means free at sample
        // time. An acq count FROZEN between two alive: lines is the
        // signature of a hold that's no longer progressing.
        if (d2vita_wd_gil) {
            size_t l = std::strlen(m);
            if (l + 8 < sizeof m) d2vita_wd_gil(m + l, (unsigned)(sizeof m - l));
        }
        // run=<id>:<state>:<blocks> field: PER-RUNNER liveness. Two
        // successive alive: lines are enough to read a freeze — a counter
        // that moves while frames= is stuck names STARVATION; none moving
        // means everything is stopped, and the state (R/B/P) says whether
        // that's a healthy wait.
        if (d2vita_wd_run) {
            size_t l = std::strlen(m);
            // Always called whenever there's room left: under the space
            // needed, the field reads "run=?" and stays PRESENT — a field
            // that vanishes because the line was full would be
            // indistinguishable from "coop backend".
            if (l + 8 < sizeof m) d2vita_wd_run(m + l, (unsigned)(sizeof m - l));
        }
        d2vita_progress(m);
        // Native ports: served count per target + total fallbacks. This is
        // what tells you, on console, whether a port even ran at all — and
        // a rising fallback count means the fast-path condition isn't holding.
        { char h[320];
          // blit=: the CELL blit (g_blitN). The single biggest item in the
          // rendering budget, and it used to be published only at shutdown —
          // invisible on any bench run. Without it, "cells per frame" can't
          // be computed, the missing denominator for every rendering lever.
          // lent= is the virtual-path fallback: rising means the fast-path
          // condition isn't holding and the expected gain isn't there.
          // dcc=<servis>/<replis> ko=<octets decodes>: the native DCC decoder,
          // cumulative. A delta that never settles while the scene is static
          // is a sprite cache too small for the zone -- invisible before,
          // the [dcc] line only came out at shutdown.
          // lumdisque= / lumdyn= <servis>/<replis>: NATIVELIGHTDISC (0x4748d0)
          // and NATIVELIGHTDYN (0x474d70), same reason -- a bench pass is
          // killed, never reaches the shutdown summary.
          std::snprintf(h, sizeof h,
                        "hot: grille=%llu coll=%llu rle=%llu lum=%llu blend=%llu expl=%llu blit=%llu lent=%llu dcc=%llu/%llu ko=%llu lumdisque=%llu/%llu lumdyn=%llu/%llu",
                        d2rt_hot_stat(0), d2rt_hot_stat(1), d2rt_hot_stat(2),
                        d2rt_hot_stat(3), d2rt_hot_stat(4), d2rt_hot_stat(5),
                        d2rt_hot_stat(11), d2rt_hot_stat(13),
                        d2rt_hot_stat(100), d2rt_hot_stat(101), d2rt_hot_stat(102) >> 10,
                        d2rt_hot_stat(120), d2rt_hot_stat(121), d2rt_hot_stat(122), d2rt_hot_stat(123));
          d2vita_progress(h);
          // Per-core occupancy over the window, from the kernel's own idle
          // clocks. Every other line here is per-subsystem; none of them sums
          // to the wall, so "CPU-bound or waiting" was never answerable. A
          // core with neither idle nor switch movement is printed "-" (not
          // active for us), never as 100 %. The raw c0 idle delta is kept on
          // the line so the unit can be checked against the window: an
          // occupancy figure whose unit was never verified is not a figure.
          { static SceKernelSystemInfo prev; static uint64_t prevT = 0; static bool armed = false;
            SceKernelSystemInfo si; std::memset(&si, 0, sizeof si); si.size = sizeof si;
            const int rs = sceKernelGetSystemInfo(&si);
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (rs < 0) {
                char c[112]; std::snprintf(c, sizeof c, "cpu: sceKernelGetSystemInfo rc=0x%08x -- census indisponible", (unsigned)rs);
                d2vita_progress(c);
            } else if (!armed) {
                armed = true; prev = si; prevT = now;
                char c[112]; std::snprintf(c, sizeof c, "cpu: census arme (activeCpuMask=0x%08x)", (unsigned)si.activeCpuMask);
                d2vita_progress(c);
            } else {
                const uint64_t win = now - prevT;
                char c[288]; int w = std::snprintf(c, sizeof c, "cpu(10s): occupes");
                for (int k = 0; k < 4 && w < (int)sizeof c - 40; ++k) {
                    const uint64_t idle = si.cpuInfo[k].idleClock - prev.cpuInfo[k].idleClock;
                    const uint32_t sw = si.cpuInfo[k].threadSwitchCount - prev.cpuInfo[k].threadSwitchCount;
                    if (!idle && !sw) { w += std::snprintf(c + w, sizeof c - w, " c%d=-", k); continue; }
                    if (!win || idle > win) { w += std::snprintf(c + w, sizeof c - w, " c%d=?(idle>fenetre)", k); continue; }
                    w += std::snprintf(c + w, sizeof c - w, " c%d=%u%%", k, (unsigned)((win - idle) * 100ull / win));
                }
                if (w < (int)sizeof c - 40)
                    w += std::snprintf(c + w, sizeof c - w, " | commutations/s");
                for (int k = 0; k < 4 && w < (int)sizeof c - 24; ++k) {
                    const uint32_t sw = si.cpuInfo[k].threadSwitchCount - prev.cpuInfo[k].threadSwitchCount;
                    w += std::snprintf(c + w, sizeof c - w, " c%d=%llu", k, win ? (unsigned long long)sw * 1000000ull / win : 0ull);
                }
                if (w < (int)sizeof c - 24)
                    std::snprintf(c + w, sizeof c - w, " | brut: fenetre=%lluus c0-idle=%lluus",
                                  (unsigned long long)win,
                                  (unsigned long long)(si.cpuInfo[0].idleClock - prev.cpuInfo[0].idleClock));
                d2vita_progress(c);
                prev = si; prevT = now;
            }
          }
          // Sized 480, not 288: the engine's line carries several numeric
          // fields (peak, rms, gain0, output-error, flow) and was close to
          // truncation. The engine only appends the embedder's codec
          // counters if there's room left, so a too-short buffer would drop
          // them SILENTLY — exactly the failure mode these fields exist to
          // close. Fixed text (162 B) + fifteen counters: 480 leaves margin.
          { char au[480]; if (d2rt::dsound::stat_line(au, sizeof au) > 0) d2vita_progress(au); }
          // D2_SONDIAG only: underrun / clipping counters (silent otherwise).
          { char sd[640]; if (d2rt::dsound::diag_line(sd, sizeof sd) > 0) d2vita_progress(sd); }
          // Cell-loop census (D2_CELLCENSUS). A SEPARATE line, not more
          // fields: the hot: line already has eight fields and serves as a
          // stable series comparable across logs. Silent when the census
          // isn't armed, since a permanent zero would look like a dead
          // counter.
          if (d2rt_hot_stat(14)) {
              char cl[176];
              std::snprintf(cl, sizeof cl,
                  "cellules: appels=%llu declarees=%llu pures=%llu | ign=%llu rej=%llu plate=%llu clip=%llu horspiste=%llu",
                  d2rt_hot_stat(14), d2rt_hot_stat(15), d2rt_hot_stat(16),
                  d2rt_hot_stat(17), d2rt_hot_stat(18), d2rt_hot_stat(19),
                  d2rt_hot_stat(20), d2rt_hot_stat(21));
              d2vita_progress(cl);
          }
          // Cell-loop port (NATIVECELLLOOP). The fallback is broken down BY
          // REASON: a bare total would force guessing where it comes from.
          if (d2rt_hot_stat(22) || d2rt_hot_stat(24)) {
              char bl[208];
              std::snprintf(bl, sizeof bl,
                  "boucle: servis=%llu cellules=%llu dont-ECHELLE=%llu repli=%llu (degrade=%llu echelle=%llu vuehote=%llu trop=%llu tables=%llu)",
                  d2rt_hot_stat(22), d2rt_hot_stat(23), d2rt_hot_stat(46), d2rt_hot_stat(24),
                  d2rt_hot_stat(25), d2rt_hot_stat(29), d2rt_hot_stat(26),
                  d2rt_hot_stat(27), d2rt_hot_stat(28));
              d2vita_progress(bl);
          }
          // Fidelity of the flat wrapper at Game+0x415240. Storm serializes
          // ALL threads through ONE global buffer there (ds:0x77903c,
          // critical section 0x779080), so its residue chain is unique.
          // "distinct-threads > 1" with a per-thread buffer means our chain
          // CANNOT match the original's — and this wrapper has never had a
          // cross-checking oracle (D2_EXPLVERIFY only covers 0x41e000).
          // "max-output" guards the other risk: the caller has to invent a
          // 256 KiB capacity figure, since the ABI doesn't provide one.
          if (d2rt_hot_stat(72)) {
              char sf[176];
              std::snprintf(sf, sizeof sf,
                  "scompplat: appels=%llu fils-distincts=%llu sortie-max=%llu o%s",
                  d2rt_hot_stat(72), d2rt_hot_stat(73), d2rt_hot_stat(74),
                  d2rt_hot_stat(73) > 1 ? "  ATTENTION CHAINES MULTIPLES" : "");
              d2vita_progress(sf);
          }
          // Trap takes per frame — the denominator for the whole "traversal"
          // cost line. It used to exist only in the final report, so it was
          // never readable on console (a native+MAXFRAMES run never reaches
          // it). Without it, a per-traversal cost figure can't be converted
          // into a share of frame time, and a porting decision ends up
          // resting on a guess. The sum over the 4096 slots is computed HERE,
          // once per window: the hot path pays nothing beyond the bump
          // that's already in place.
          { static uint64_t s_prevTraps = 0; static int s_prevFrames = 0;
            if (d2rt::trapcnt::base) {
                uint64_t tot = 0;
                for (uint32_t i = 0; i < d2rt::trapcnt::kMax; ++i) tot += d2rt::trapcnt::hits[i];
                const int fr = g_wd_frames ? *g_wd_frames : 0;
                const uint64_t dT = tot - s_prevTraps;
                const int dF = fr - s_prevFrames;
                char tp[160];
                std::snprintf(tp, sizeof tp,
                    "traps: total=%llu fenetre=%llu images=%d par-image=%llu",
                    (unsigned long long)tot, (unsigned long long)dT, dF,
                    (unsigned long long)(dF > 0 ? dT / (uint64_t)dF : 0));
                d2vita_progress(tp);
                // D2_TRAPTOP=1: the 12 busiest slots of the window, per frame,
                // named — shims AND intrinsics (trapcnt counts both). Says
                // which traps make up the ~1000 round trips per frame.
                static int s_top = -1; if (s_top < 0) s_top = std::getenv("D2_TRAPTOP") ? 1 : 0;
                static uint64_t s_prevHit[d2rt::trapcnt::kMax];
                if (s_top && dF > 0) {
                    uint32_t best[12]; uint64_t bv[12]; int nb = 0;
                    for (uint32_t i = 0; i < d2rt::trapcnt::kMax; ++i) {
                        const uint64_t d = d2rt::trapcnt::hits[i] - s_prevHit[i];
                        s_prevHit[i] = d2rt::trapcnt::hits[i];
                        if (!d) continue;
                        int j;
                        if (nb < 12) j = nb++;
                        else if (bv[11] < d) j = 11;
                        else continue;
                        best[j] = i; bv[j] = d;
                        for (; j > 0 && bv[j-1] < bv[j]; --j) { std::swap(bv[j], bv[j-1]); std::swap(best[j], best[j-1]); }
                    }
                    char tt[900]; int w = std::snprintf(tt, sizeof tt, "traps/top:");
                    for (int k = 0; k < nb && w < (int)sizeof tt - 64; ++k) {
                        const char* t = wx86_slot_tag(best[k]); const char* b = t ? std::strchr(t, '!') : nullptr;
                        w += std::snprintf(tt + w, sizeof tt - w, " %s=%llu", b ? b + 1 : (t ? t : "?"),
                                           (unsigned long long)(bv[k] / (uint64_t)dF));
                    }
                    d2vita_progress(tt);
                }
                if (dyn86_blksamp_built && dF > 0) {
                    static unsigned long long pc = 0, pt = 0, ph = 0, pi = 0, pa = 0;
                    const unsigned long long c = dyn86_dbg_calls, t = dyn86_dbg_tests, h = dyn86_dbg_hashb,
                                             iv = dyn86_dbg_inval, al = dyn86_dbg_always;
                    char dg[240];
                    std::snprintf(dg, sizeof dg,
                        "dbgetblock: appels=%llu/img test+hachage=%llu/img (%llu o/img) toujours-teste=%llu/img invalides=%llu",
                        (c - pc) / (unsigned long long)dF, (t - pt) / (unsigned long long)dF,
                        (h - ph) / (unsigned long long)dF, (al - pa) / (unsigned long long)dF, iv - pi);
                    d2vita_progress(dg);
                    pc = c; pt = t; ph = h; pi = iv; pa = al;
                }
                s_prevTraps = tot; s_prevFrames = fr;
            } }
          // Cell-loop fork-join (D2_CELLPAR). The final report never arrives
          // on console (a run doesn't exit cleanly): without this line, an
          // armed leg and a dead leg would produce the same log. Published
          // as soon as a worker runs, even at zero calls — "workers=2
          // calls=0" is exactly the diagnostic that would otherwise be
          // missing.
          if (d2rt_hot_stat(85)) {
              char cp[224];
              const unsigned long long joins = d2rt_hot_stat(77);
              std::snprintf(cp, sizeof cp,
                  "cellpar: ouvriers=%llu appels=%llu (seq=%llu) cellules-ouvriers=%llu"
                  " jointures=%llu attente-max=%llu moy=%llu vols=%llu chev=%llu vides=%llu",
                  d2rt_hot_stat(85), d2rt_hot_stat(75), d2rt_hot_stat(84),
                  d2rt_hot_stat(76), joins, d2rt_hot_stat(78),
                  joins ? d2rt_hot_stat(79) / joins : 0ull,
                  d2rt_hot_stat(80), d2rt_hot_stat(81), d2rt_hot_stat(83));
              d2vita_progress(cp);
              // Load balance (D2_CELLPARSHARE). A SEPARATE line: the previous
              // one already has ten fields and serves as a comparable series
              // across logs. "share" = what the workers ACTUALLY received
              // (span bytes, then cells drawn), not what the knob requested.
              // Both wait times should trend toward zero TOGETHER; the
              // "worker-prologue" floor is serial work that no amount of
              // sharing can hand off to the worker.
              { const unsigned long long spW = d2rt_hot_stat(94), spC = d2rt_hot_stat(95);
                const unsigned long long ceW = d2rt_hot_stat(76), ceC = d2rt_hot_stat(93);
                const unsigned long long prises = d2rt_hot_stat(98);
                char eq[208];
                std::snprintf(eq, sizeof eq,
                    "cellpar-part: demandee=%llu%% (0=egale) obtenue-octets=%llu%% obtenue-cellules=%llu%%"
                    " | attente appelant=%llu ouvrier-prologue=%llu ouvrier-hors-appel=%llu (prises=%llu)",
                    d2rt_hot_stat(99),
                    (spW + spC) ? spW * 100ull / (spW + spC) : 0ull,
                    (ceW + ceC) ? ceW * 100ull / (ceW + ceC) : 0ull,
                    joins ? d2rt_hot_stat(79) / joins : 0ull,
                    prises ? d2rt_hot_stat(96) / prises : 0ull,
                    prises ? d2rt_hot_stat(97) / prises : 0ull,
                    prises);
                d2vita_progress(eq); }
          }
          // Read-back core map. A requested pin is not an obtained one: this
          // line publishes, for each host thread, what it asked for, the rc
          // it got, the mask READ BACK, and above all the LAST core it ran
          // on — the only one of these figures that's an actual measurement.
          wx86_vita_core_window_line();
          // Pipelined presentation (D2_PRESENTTHREAD). Published ONLY when
          // the thread is armed: the control leg has no line at all, so an
          // armed leg showing images=0 means a dead thread, not silence.
          // "attente-rendu" is what the RENDER thread still pays: if it stays
          // small next to the roughly one thousand microseconds presentation
          // used to cost, the offload actually happened.
          if (g_pt_run) {
              char pp[208];
              std::snprintf(pp, sizeof pp,
                  "present: images=%u copies=%u attente-rendu=%uus/%u tours retard=%u expire=%u course=%u coeur-relu=%d (demande=%d rc=0x%08x)",
                  g_pt_images, g_pt_copies, g_pt_waitus, g_pt_waitn,
                  g_pt_late, g_pt_expire, g_pt_race, g_pt_cpu,
                  g_pt_core, (unsigned)g_pt_aff_rc);
              d2vita_progress(pp);
          }
          // Critical sections served intrinsically. Silent until something
          // has actually been served: the control leg has no line at all, so
          // an armed leg WITHOUT this line served nothing.
          { const unsigned long long ce = d2rt_cs_stat(0), cl = d2rt_cs_stat(2);
            if (ce || cl) { char cs[160];
                std::snprintf(cs, sizeof cs,
                    "csintrin: enter=%llu (replis=%llu) leave=%llu esp-hisse=%llu",
                    ce, d2rt_cs_stat(1), cl, d2rt_cs_stat(3));
                d2vita_progress(cs); } }
          // D2_FASTSYNC: same discipline — no line unless something was
          // served lock-free (the control leg has none).
          { const unsigned long long fe = d2rt_fastsync_stat(0), fl = d2rt_fastsync_stat(1), ft = d2rt_fastsync_stat(2);
            if (fe || fl || ft) { char fs[160];
                std::snprintf(fs, sizeof fs, "fastsync: enter=%llu leave=%llu tick=%llu (cumul, sans GIL)", fe, fl, ft);
                d2vita_progress(fs); } }
          // Clocks READ BACK every window. The startup "clocks:" line isn't
          // enough: an external tool (PSVshell) can change the clock speed
          // MID-SESSION — this is even part of the clock-ramp workflow
          // (setting 333 during loading). The proof needs to date from the
          // measured window, not from boot.
          // GPU and its xbar clock are in this line too: a GPU running below
          // 222 MHz (or an xbar below 166) would explain part of any GPU
          // wait time, and the startup "clocks:" line only read back ARM and
          // bus — the GPU requests were never verified. A knob that's never
          // read back is a knob you can't be sure took effect.
          { char ck[128];
            std::snprintf(ck, sizeof ck, "clk: arm=%d bus=%d gpu=%d xbar=%d",
                          scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(),
                          scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency());
            d2vita_progress(ck); }
          // Memory gauge, published every window. Kernel pools AND the
          // newlib heap (uordblks = current malloc'd bytes, the only thing
          // operator new draws from). Out-of-memory here surfaces as an
          // abort (std::bad_alloc), not a typical crash, and a gauge that
          // steps down window over window points at the culprit before it
          // happens.
          { SceKernelFreeMemorySizeInfo fi; fi.size = sizeof fi;
            const int r = sceKernelGetFreeMemorySize(&fi);
            struct mallinfo mi = mallinfo();
            // Breakdown: what comes from box86 vs the rest of the runtime.
            // Without this split, "the heap grew by 8 MiB" doesn't point at
            // anyone in particular.
            char mm[320];   // must fit "dont box86: ..." without truncating
            std::snprintf(mm, sizeof mm,
              "MEM: libre user=%d Ko cdram=%d Ko phycont=%d Ko (rc=%d) | tas newlib: en-cours=%d Ko reserve=%d/%u Ko libre=%d Ko | dont box86: custom=%u Ko (refus=%u) sauts=%u Ko | piscine RW %u/%u Ko | piscine JIT %u/%u Ko | fautes: smc=%u rec=%u mprotect=%u",
              fi.size_user>>10, fi.size_cdram>>10, fi.size_phycont>>10, r,
              (int)(mi.uordblks>>10), (int)(mi.arena>>10), _newlib_heap_size_user>>10, (int)(mi.fordblks>>10),
              (unsigned)d2rt_box86_custommalloc_kb(), dyn86_meta_allocfail, (unsigned)d2rt_box86_jmptbl_kb(),
              dyn86_rwpool_used>>10, dyn86_rwpool_size>>10,
              dyn86_jitpool_used>>10, dyn86_jitpool_size>>10,
              dyn86_vita_smc_faults(), dyn86_vita_fault_records(), dyn86_vita_mprotect_calls);
            d2vita_progress(mm); }
          // D2_NATPROF: TIME per trap slot within the window (native ports +
          // shims), top 8. The denominator is the window duration (~10 s)
          // and the frame count (frames: line): "total" divided by frames
          // gives host ms per frame. A measurement instrument.
          if (d2rt_natprof) {
              static char nb[1400];
              int nl = d2rt_natprof_lines(nb, sizeof nb, 8);
              if (nl > 0) { char* p = nb; while (*p) { char* e = strchr(p, '\n'); if (e) *e = 0;
                                                     d2vita_progress(p); if (!e) break; p = e + 1; } }
          }
          // Translator expansion. Always published: this is a fact about the
          // shipped binary, not an A/B instrument, and it's the only figure
          // that says how much ARM code the translator produces per unit of
          // guest work. Expressed in thousandths, not as a float (no %f in
          // this log).
          if (dyn86_emit_x86_bytes) {
              const unsigned long long r =
                  dyn86_emit_arm_bytes * 1000ull / dyn86_emit_x86_bytes;
              char ex[160];
              std::snprintf(ex, sizeof ex,
                  "emis: blocs=%llu x86=%lluo arm=%lluo expansion=%llu.%03llux",
                  dyn86_emit_blocks, dyn86_emit_x86_bytes, dyn86_emit_arm_bytes,
                  r / 1000ull, r % 1000ull);
              d2vita_progress(ex);
          }
          // fastmmu: same window as "emis:", same reason — the final report
          // never arrives on console when a run ends via MAXFRAMES. Published
          // as soon as a site has been RECOGNIZED, including in the control
          // leg: "folded=0 links=0" there proves the control is clean, and an
          // armed leg reading zero would be an empty pass.
          // The numbers are TRANSLATED SITES, not executions.
          if (dyn86_mmu_sites || dyn86_mmu_st_heads || dyn86_mmu_st_links) {
              char mm[224];
              std::snprintf(mm, sizeof mm,
                  "mmu: fold=%d sites=%lu pliables=%lu plies=%lu | stack=%d tetes=%lu maillons=%lu"
                  " (pop=%lu push=%lu) | refus emis=%lu saut=%lu famille=%lu",
                  dyn86_mmufold, dyn86_mmu_sites, dyn86_mmu_foldable, dyn86_mmu_folds,
                  dyn86_mmustack, dyn86_mmu_st_heads, dyn86_mmu_st_links,
                  dyn86_mmu_st_pop, dyn86_mmu_st_push,
                  dyn86_mmu_st_rej_pos, dyn86_mmu_st_rej_pred, dyn86_mmu_st_rej_kind);
              d2vita_progress(mm);
          }
          // D2_NOPEND: block-end sites where X_PEND was RELEASED or KEPT.
          // Published as soon as the knob is armed, so "released=0" is
          // itself a readable result (an armed but inert leg).
          if (dyn86_nopend) {
              char np[160];
              std::snprintf(np, sizeof np,
                  "nopend: mode=%d relaches=%lu gardes=%lu",
                  dyn86_nopend, dyn86_nopend_dropped, dyn86_nopend_kept);
              d2vita_progress(np);
          }
          // Native intrinsics (D2_INTRIN): SAME window, SAME reason. The
          // line prints AS SOON AS the mechanism is armed, so "served=0" is
          // itself a readable result instead of an unexplained silence.
          if (dyn86_intrin_on) {
              char it[1024];
              if (dyn86_intrin_report(it, sizeof it) > 0) d2vita_progress(it);
              if (d2_proj_ver_n) {
                  char v[128];
                  std::snprintf(v, sizeof v,
                                "projverify: compares=%llu divergences=%llu sautes=%llu",
                                (unsigned long long)d2_proj_ver_n,
                                (unsigned long long)d2_proj_ver_bad,
                                (unsigned long long)d2_proj_ver_skip);
                  d2vita_progress(v);
              }
              { char v[240]; if (d2_intrin_verify_line(v, sizeof v) > 0) d2vita_progress(v); }
          }
          // memintrin (D2_MEMINTRIN): same window, same reason as "mmu:". The
          // only place this used to be published was main()'s end-of-run
          // report, which never arrives on console once the frame counter
          // stalls and the run gets killed. A separate "FRAME PROFILE" output
          // existing proves nothing about this one. Published as soon as the
          // knob is armed, so "calls=0" is itself a readable result instead
          // of an unexplained silence.
          if (dyn86_memintrin) {
              char mi[288];
              std::snprintf(mi, sizeof mi,
                  "memintrin: mode=%d | memcpy appels=%llu servis=%llu replis=%llu octets=%llu"
                  " | memset appels=%llu servis=%llu replis=%llu octets=%llu"
                  " | rejets arene=%llu taille=%llu"
                  " | en-ligne: sequences=%llu oracle=%llu/%llu",
                  dyn86_memintrin,
                  (unsigned long long)(dyn86_mi_cpy_served + dyn86_mi_cpy_fb),
                  (unsigned long long)dyn86_mi_cpy_served,
                  (unsigned long long)dyn86_mi_cpy_fb,    (unsigned long long)dyn86_mi_cpy_bytes,
                  (unsigned long long)(dyn86_mi_set_served + dyn86_mi_set_fb),
                  (unsigned long long)dyn86_mi_set_served,
                  (unsigned long long)dyn86_mi_set_fb,    (unsigned long long)dyn86_mi_set_bytes,
                  (unsigned long long)dyn86_mi_rej[0],    (unsigned long long)dyn86_mi_rej[1],
                  (unsigned long long)dyn86_mi_fast_blocks,
                  (unsigned long long)dyn86_mi_fc_bad,    (unsigned long long)dyn86_mi_fc_n);
              d2vita_progress(mi);
          }
          // UNAL: 64-bit x87 "parity" accesses (LDRD/STRD that box86 assumes
          // are aligned) routed through host helpers — total count, and how
          // many were actually UNALIGNED (unpredictable on A9, tolerated by
          // qemu). Printed on first occurrence, then on each new unaligned
          // address.
          { static uint32_t s_unalSeen = 0xFFFFFFFFu;
            const uint32_t ut = dyn86_unal_stat(0), un = dyn86_unal_stat(1);
            if (ut && un != s_unalSeen) { s_unalSeen = un; char ua[160];
                std::snprintf(ua, sizeof ua, "UNAL x87q: appels=%u NON-ALIGNES=%u derniere=%08x site=%u",
                              ut, un, dyn86_unal_stat(2), dyn86_unal_stat(3));
                d2vita_progress(ua); } }
          // Decompressor cross-checker (D2_EXPLVERIFY). Published as soon as
          // the comparison runs: "0 divergences" out of N calls is the
          // result, and N needs to be visible to know whether that's
          // meaningful.
          if (d2rt_hot_stat(63)) {
              char xv[128];
              std::snprintf(xv, sizeof xv, "explverify: compares=%llu divergences=%llu",
                            d2rt_hot_stat(63), d2rt_hot_stat(64));
              d2vita_progress(xv);
          }
          // Writes REFUSED by the per-write guard. This is the counter the
          // aggregate guard alone couldn't produce.
          // kind: 0=flat 1=scaled 2=scaled-clipped 3=flat-clipped
          if (d2rt_hot_stat(22) || d2rt_hot_stat(24)) {
              char we[192];
              std::snprintf(we, sizeof we,
                  "ecritures: refusees=%llu | 1ere: feuille=%llu off=%llu len=%llu span=%llu",
                  d2rt_hot_stat(67), d2rt_hot_stat(71), d2rt_hot_stat(68),
                  d2rt_hot_stat(69), d2rt_hot_stat(70));
              d2vita_progress(we);
          }
          // Image guard rail. Published EVEN AT ZERO as long as the port
          // runs: the zero itself is the result ("our writes never leave the
          // DIB"), and a silent line couldn't be told apart from a dead
          // counter. Also prints the DIB's extent and the FIRST offending
          // extent, since a nonzero counter alone wouldn't say how far out
          // of bounds it went or on which side.
          if (d2rt_hot_stat(22) || d2rt_hot_stat(24) || d2rt_hot_stat(56)) {
              char ob[208];
              std::snprintf(ob, sizeof ob,
                  "image: hors-DIB boucle=%llu blit=%llu replis=%llu | DIB=[%08llx,%08llx) | 1ere fautive=[%08llx,%08llx)",
                  d2rt_hot_stat(55), d2rt_hot_stat(56), d2rt_hot_stat(61),
                  d2rt_hot_stat(59), d2rt_hot_stat(59) + d2rt_hot_stat(60),
                  d2rt_hot_stat(57), d2rt_hot_stat(58));
              d2vita_progress(ob);
          }
          // Frame shape (D2_LOOPSHAPE): what decides whether a dedicated
          // thread makes sense. intrus/img = frame writes that landed INSIDE
          // the burst without being part of it — exactly what an offload
          // would break. window% = the share of the frame left AFTER the
          // burst, i.e. the time another core would have to absorb the work.
          if (d2rt_hot_stat(30)) {
              unsigned long long F = d2rt_hot_stat(30);
              char fo[200];
              std::snprintf(fo, sizeof fo,
                  "forme: trames=%llu ev/img=%.1f boucle/img=%.1f avant=%.1f INTRUS=%.1f apres=%.1f | rafale=%.1fms fenetre=%.1fms (%.0f%% de %.1fms)",
                  F,
                  (double)d2rt_hot_stat(31)/F, (double)d2rt_hot_stat(32)/F,
                  (double)d2rt_hot_stat(33)/F, (double)d2rt_hot_stat(34)/F,
                  (double)d2rt_hot_stat(35)/F,
                  (double)d2rt_hot_stat(36)/F/1000.0,
                  (double)d2rt_hot_stat(37)/F/1000.0,
                  d2rt_hot_stat(38) ? 100.0*(double)d2rt_hot_stat(37)/(double)d2rt_hot_stat(38) : 0.0,
                  (double)d2rt_hot_stat(38)/F/1000.0);
              d2vita_progress(fo);
          }
#ifdef D2_TLSWRAP
          // emutls chains ACTUALLY executed, paired with acq in the SAME
          // line: without that pairing, the ratio would depend on a
          // different line whose acq field disappears when the GIL isn't
          // held (sched_native.cpp:52) — exactly the kind of ambiguity this
          // logging discipline avoids.
          { d2rt::gil::Probe pr; d2rt::gil::probe(&pr);
            char e[128];
            std::snprintf(e, sizeof e, "emutls: appels=%u prises=%u",
                          d2_emutls_calls, pr.acq);
            d2vita_progress(e);
            char tp[240]; if (d2_tlswrap_dump(tp, sizeof tp) > 0) d2vita_progress(tp); }
#endif
          // Fallbacks PER TARGET, only when nonzero. A bare total forces
          // guessing which one grew and why; correlating its slope with
          // another line's is a detour this breakdown removes entirely.
          if (d2rt_hot_stat(6)) {
              std::snprintf(h, sizeof h, "hot-replis: lum=%llu blend=%llu SCompExplode=%llu scomp=%llu",
                            d2rt_hot_stat(7), d2rt_hot_stat(8), d2rt_hot_stat(9), d2rt_hot_stat(10));
              d2vita_progress(h); } }
        if (g_wd_stop) return 0;      // demande arrivee pendant la periode
        // Frame counter stalled since the last beat -> dump guest threads.
        static int lastf=-2;
        int f = g_wd_frames ? *g_wd_frames : -1;
        if (f == lastf && d2vita_wd_threads) d2vita_wd_threads();
        lastf = f;
        // D2_EIPAUTO=N: profile every N watchdog periods (10 s each). Frames
        // keep advancing during a network stall, so this dump can't be
        // conditioned on a stalled frame counter: the stall being chased
        // leaves rendering alive.
        if (d2vita_wd_eipdump) {
            static const char* ea = getenv("D2_EIPAUTO");
            static const int every = ea ? atoi(ea) : 0;
            static int beat = 0;
            if (every > 0 && ++beat % every == 0) d2vita_wd_eipdump();
        }
    }
    return 0;
}
} // namespace

void d2vita_watchdog_stop() { g_wd_stop = true; }

// Clean shutdown of the presentation thread (same reason as the watchdog's:
// a thread still running during teardown touches pointers whose state
// vanishes underneath it). Waits for it to exit its loop, bounded to 1 s: a
// stuck thread must not prevent the process from exiting.
void d2vita_present_stop() {
    if (!g_pt_run) return;
    g_pt_run = 0;
    __sync_synchronize();
    for (int i = 0; i < 100 && g_pt_th >= 0; ++i) {
        SceKernelThreadInfo ti; std::memset(&ti, 0, sizeof ti); ti.size = sizeof ti;
        if (sceKernelGetThreadInfo(g_pt_th, &ti) < 0) break;
        if (ti.status & (SCE_THREAD_DORMANT | SCE_THREAD_STOPPED)) break;
        sceKernelDelayThread(10000);
    }
    char m[176];
    std::snprintf(m, sizeof m,
        "present(final): images=%u copies=%u attente-rendu=%uus/%u tours retard=%u expire=%u course=%u coeur-relu=%d",
        g_pt_images, g_pt_copies, g_pt_waitus, g_pt_waitn,
        g_pt_late, g_pt_expire, g_pt_race, g_pt_cpu);
    d2vita_progress(m);
}

void d2vita_watchdog_start(const unsigned long long* pump_count, const int* frames, const unsigned long long* reads,
                           const unsigned int* eip, const unsigned long long* switches,
                           const unsigned long long* io_us, const unsigned long long* jit_ns,
                           const unsigned int* jit_count,
                           const unsigned int* fam_detections, const unsigned int* fam_naps,
                           const unsigned int* esp) {
    g_wd_pump = pump_count; g_wd_frames = frames; g_wd_reads = reads; g_wd_eip = eip; g_wd_sw = switches;
    g_wd_io = io_us; g_wd_jit = jit_ns; g_wd_jitn = jit_count;
    g_wd_famd = fam_detections; g_wd_famn = fam_naps;
    g_wd_sp = esp;
    // 5 s stall dump: same registration point as the watchdog, because it
    // reads exactly the pointers just published. Without it a freeze inside a
    // translated block left NOTHING in boot_progress (no new PROLOG, and the
    // next alive: line up to 10 s away, or never if the watchdog was never
    // started -- the D2_RUNEXE path, fixed at its call site).
    { const char* e = std::getenv("D2_STALLWATCH");
      if (!(e && *e == '0')) {
          SceUID st = sceKernelCreateThread("d2_stallwatch", stall_thread, 0x10000100,
                                            16 * 1024, 0, 0, nullptr);
          if (st < 0) {
              char m[96]; std::snprintf(m, sizeof m,
                  "blocage: CreateThread KO (rc=0x%08x) -- sonde de blocage ABSENTE", (unsigned)st);
              d2vita_progress(m);
          } else {
              const int spr = wx86_vita_pin_thread(st, (int)d2vita_core_mask(1), nullptr);
              const int ssr = sceKernelStartThread(st, 0, nullptr);
              char m[176]; std::snprintf(m, sizeof m,
                  "blocage: sonde ARME (5 s sans pompe/image/lecture => une ligne eip/esp/shim dans stall.txt ET boot_progress; %s prio=0x10000100)",
                  ssr < 0 ? "StartThread KO" : (spr < 0 ? "epinglage KO" : "epinglee"));
              d2vita_progress(m);
              if (ssr < 0) sceKernelDeleteThread(st);
          }
      } }
    { const char* e = std::getenv("D2_TIMESAMP");
      if (e && *e && *e != '0') {
          SceUID ts = sceKernelCreateThread("d2_timesamp", timesamp_thread, 0x10000100,
                                            16 * 1024, 0, 0, nullptr);
          if (ts >= 0) { sceKernelStartThread(ts, 0, nullptr);
              char m[120]; std::snprintf(m, sizeof m,
                  "timesamp: ARME — EIP invite preleve toutes les %s us (parts = parts de TEMPS)", e);
              d2vita_progress(m); } } }
    SceUID th = sceKernelCreateThread("d2_watchdog", watchdog_thread, 0x10000100,
                                      16 * 1024, 0, 0, nullptr);
    if (th >= 0) {
        // Pinned to USER_2 by its CREATOR, before start. Default affinity and
        // USER_1 were both found to leave the watchdog silently starved;
        // USER_2 is the core proven live — presentation runs there too.
        // Contention is negligible: presentation (WaitSema), the
        // anti-starvation heartbeat (naps <= 50 ms) and the watchdog (10 s)
        // are all blocking waiters at the same priority, and a DelayThread
        // nap is known to yield to a ready same-priority thread. rc is
        // checked: a possibly-captive watchdog must announce that at boot,
        // not be inferred from its silence.
        // D2_COEURS position 1. Default "2" = USER_2, matching prior behavior
        // exactly.
        const unsigned wmask = (unsigned)d2vita_core_mask(1);
        int prc = wx86_vita_pin_thread(th, (int)wmask, nullptr);
        d2vita_core_register("chien", th, wmask, prc);
        if (prc < 0) {
            char m[112];
            std::snprintf(m, sizeof m,
                "watchdog: epinglage masque 0x%x KO (rc=0x%08x) — chien possiblement captif",
                wmask, (unsigned)prc);
            d2vita_progress(m);
        }
        // Start rc checked too (same discipline as the pin): an ABSENT
        // watchdog must announce itself at boot — its silence is exactly the
        // symptom being instrumented for. On failure: DeleteThread (a
        // created-but-never-started thread still holds its TCB + stack).
        int src = sceKernelStartThread(th, 0, nullptr);
        if (src < 0) {
            char m[96];
            std::snprintf(m, sizeof m,
                "watchdog: StartThread KO (rc=0x%08x) — chien de garde ABSENT", (unsigned)src);
            d2vita_progress(m);
            sceKernelDeleteThread(th);
        }
    }
}


// ============================ physical controls ==============================
// sceCtrl/sceTouch -> the runtime's input-injection grammar (d2vita_inject,
// the exact synth path D2SCRIPT uses). Called from the PeekMessageA pump (and,
// on the GDI path only, rt_boot's dumpFrame) through the weak hook
// d2vita_input_tick — in game that is about once per rendered frame, so the
// pad and touch are read as their whole sample history (pad_sampler.h), not
// one sample per tick. Current mapping:
//   left stick  = DIRECT MOVEMENT (cursor orbits the character, left click
//                 held while the stick is pushed — D2 walks continuously
//                 toward a click-held cursor)
//   right stick = free mouse look, no click (aiming, menus)
//   front touch = absolute cursor; short tap = full left click
//   L=left click (held)  R=right click (held)  Square(held)=Alt
//   Cross=R walk/run toggle  Circle=Shift (held)  Triangle=W weapon swap
//   D-pad = belt potions 1-4  |  Start=Escape
//   R is ALSO the r+ combo layer (its own click is independent of this
//   role), and L is likewise the l+ combo layer (free/unbound by default):
//   R+Triangle=virtual keyboard  R+D-pad=F1..F4  R+Select=Space
//   Select = radial menu (see radial_menu.h): skill tree, quests, automap,
//   inventory, chat, party, character — replaces the older R+Cross=C,
//   R+Circle=S, R+Square=Q, Triangle=Tab bindings. The virtual keyboard opens
//   via R+Triangle (Triangle alone still swaps weapons).
// Remap without a rebuild: ux0:data/AOE2/controls.txt ("cross=rclick",
// "r+triangle=f5", "l+circle=perso", "l=rclick", "r=none",
// "select=inv", "orbit=140", "sens=10", "deadzone=0.25", "anchor_y=470").
// A reference copy, fully commented, ships at app0:controls.reference.txt
// and is copied to ux0:data/AOE2/controls.txt on first boot only (never
// overwrites a file the player already has). Every rejected key or value in
// an existing controls.txt is now named in boot_progress.txt instead of
// silently doing nothing (see load_controls_txt()'s `warn` lambda).
extern "C" { __attribute__((weak)) void d2gxm_shot_request(void); }
extern "C" void d2vita_inject(const char* act, int a, int b);
// Focus of a system-class child window (0 = none). Weak: a host build without
// the USER32 unit simply falls back to the D2 probe.
extern "C" uint32_t wx86_child_focus(void) __attribute__((weak));
namespace {
// A_ITEMS: item assist (held). Shows the ground-item labels by holding Alt
// for the game, and while held the D-pad browses those labels and Cross
// picks the focused one up — see platform/item_assist.h.
// A_AIM: aim assist (held) — act on the best target (what the cursor points
// at, else the hostile in the aim cone, else the nearest chest/door/NPC).
// Binding it ANYWHERE in controls.txt is also what switches the sticks to
// aim mode; see pad_core.h and docs-site/controles.md.
enum { A_NONE=ctl::ACT_NONE, A_LMB=ctl::ACT_LMB, A_RMB=ctl::ACT_RMB, A_KEY=ctl::ACT_KEY, A_ITEMS=ctl::ACT_ITEMS, A_AIM=ctl::ACT_AIM };
struct Act { int kind; int vk; };
// llayer: the L+ combo, mirroring layer's R+ role. Free (A_NONE) on every
// entry by default — l+ is purely opt-in via controls.txt, unlike r+ which
// ships four bindings (F1-F4) out of the box.
struct BtnMap { uint32_t bit; Act base, layer, llayer; };
// D2_LAGMARK=0 disables the freeze marker (up arrow); it arms automatically
// whenever D2_LAGWATCH is present, since it's meaningless without it. Cost:
// one bit test per controller read (30 Hz).
static int g_lagmark = -1;
static inline int lagmark_on(){
    if (g_lagmark < 0) {
        const char* e = getenv("D2_LAGMARK");
        if (e) g_lagmark = (e[0] && e[0] != '0') ? 1 : 0;
        else   g_lagmark = getenv("D2_LAGWATCH") ? 1 : 0;
    }
    return g_lagmark;
}
constexpr uint32_t B_SELECT=0x000001, B_START=0x000008, B_UP=0x000010, B_RIGHT=0x000020,
                   B_DOWN=0x000040, B_LEFT=0x000080, B_L=0x000100, B_R=0x000200,
                   B_TRI=0x001000, B_CIR=0x002000, B_CROSS=0x004000, B_SQR=0x008000;
BtnMap g_btn[] = {
    // Cross/Circle carry the role L used to hold alone (L/R are now the
    // click buttons, handled separately — see the L/R block further below).
    { B_CROSS,  {A_KEY,0x52}, {A_NONE,0}, {A_KEY,0x49} },    // Cross: R, walk/run (toggle) | R+: free | L+: inventory (I)
    { B_CIR,    {A_KEY,0x10}, {A_NONE,0}, {A_KEY,0x09} },   // Circle: Shift (held)         | R+: free | L+: automap (Tab)
    { B_SQR,    {A_ITEMS,0},  {A_NONE,0}, {A_KEY,0x4F} },   // Square: item assist | R+: (free: Q lives in the radial menu) | L+: mercenary inventory (O)
    { B_TRI,    {A_KEY,0x57}, {A_NONE,0}, {A_NONE,0} },     // Tri  : W weapon swap | R+: keyboard (handled separately) | L+: free
    { B_UP,     {A_KEY,0x31}, {A_KEY,0x70}, {A_NONE,0} },   // ^ potion1       | R+: F1 | L+: free
    { B_LEFT,   {A_KEY,0x32}, {A_KEY,0x71}, {A_NONE,0} },   // < potion2       | R+: F2 | L+: free
    { B_DOWN,   {A_KEY,0x33}, {A_KEY,0x72}, {A_NONE,0} },   // v potion3       | R+: F3 | L+: free
    { B_RIGHT,  {A_KEY,0x34}, {A_KEY,0x73}, {A_NONE,0} },   // > potion4       | R+: F4 | L+: free
    { B_START,  {A_KEY,0x1B}, {A_NONE,0}, {A_NONE,0} },     // Start: ESCAPE | R+Start: free | L+Start = screenshot (handled separately, always wins over l+ below)
    // Select is handled separately (see below): opens the radial menu
    // (7 sectors) immediately, unless remapped with controls.txt's
    // top-level `select=`; R+Select = Space always.
};
// Set when controls.txt itself binds that button: the Age of Empires
// default map (aoe_apply) must never overwrite a player's own line.
bool g_btn_user[sizeof g_btn / sizeof g_btn[0]] = {};
// L and R's OWN action when held alone (not a g_btn entry: L/R are also the
// r+/l+ combo-layer prefixes for every button above, which is independent of
// what pressing L or R *by itself* does). Remappable via controls.txt's
// top-level `l=`/`r=`; default to the historical hold-to-click behaviour.
// KNOWN LIMITATION: lclick/rclick track ONE shared g_lmb_btn/g_rmb_sent
// flag each, not per-source — binding l= AND r= to the same click would let
// releasing either one drop it while the other is still held. Nobody asked
// for that combination; not worth a per-source ref-count for it here.
Act g_l_act = {A_AIM,0}, g_r_act = {A_RMB,0};
// True when controls.txt set `l=` / `r=` itself: the Age of Empires map
// (aoe_apply) must not overwrite a player's own line.
bool g_l_user=false, g_r_user=false;
Act g_l_engaged = {A_NONE,0}, g_r_engaged = {A_NONE,0};
// Select's OWN action when pressed alone, remappable via top-level
// `select=`. A_NONE (the default) keeps the radial menu; any other Act
// bypasses it and fires directly instead — R+Select stays Space either way.
Act g_select_act = {A_NONE,0};
float g_cx=400.f, g_cy=300.f;                    // cursor, GAME coords
bool  g_lmb_stick=false, g_lmb_btn=false, g_lmb_sent=false, g_rmb_sent=false;
// When the held left button went down (0 = none). The stick holds still for
// D2_TAPGRIP ms after a press, and a short press releases where it started:
// Age of Empires turns any move made while the button is held into a DRAG
// selection box, and the port's jumps of 70-150 px made every tap a drag, so
// a villager under the arrow was never selected (report of 2026-12-11).
uint64_t g_clickUs = 0;
int      g_clickX = 0, g_clickY = 0;   // where that press landed (game coords)
// Travel the stick made since that press, in game px. The 60 Hz sampler adds
// to it (ptr_follow_step); lmb_update uses it to tell a TAP from a DRAG without
// trusting the tick rate. Age of Empires turns any move made while the left
// button is held into a selection box, and a box selects nothing.
float    g_clickTravel = 0.f;
// Item assist. g_ia_refs counts the held buttons bound to it (l=/r=/select=/
// any g_btn layer can each carry it); g_ia_lmb is its own held left button,
// separate from the stick and the L/R clicks so none of them can drop it.
d2ia::State g_ia; int g_ia_refs=0; bool g_ia_lmb=false, g_ia_cross_owned=false, g_ia_l_owned=false;
uint32_t g_ctl_prev=0; bool g_ctl_init=false;
// Orbit radius for direct-movement mode; still adjustable without a rebuild
// via controls.txt orbit=N.
int   g_orbit=70, g_anchor_y_pm=470;             // character anchor: y = h*470/1000
float g_sens=18.f, g_dz=0.15f;
// What the LEFT stick does for a guest that is not the D2 engine (EMPIRES):
// 0 = move the pointer (default, proved by `input: stick -> ...`),
// 1 = scroll the map (press the four arrow keys),
// 2 = nothing. Set with `stick=cursor|scroll|off` in controls.txt.
int g_stick_mode = 0;
uint32_t g_scroll_on = 0;          // arrow keys this port is holding, one bit each
bool  g_diamond=true;                            // controls.txt diamond=off hides the aim marker
int   g_itick=0;
// Tick rate (D2_INPUTHZ) and duration thresholds EXPRESSED IN TICKS. The
// base thresholds (15 and 12) assume ~60 Hz — 250 ms and 200 ms. Leaving
// them fixed while running at a lower rate would double the felt duration of
// a "short tap" and of "L held briefly", silently changing how the controls
// feel: they're recomputed from the actual tick rate instead.
int   g_in_hz=0, g_tap_ticks=15;
int   g_t_at=-1, g_t_x=0, g_t_y=0, g_t_x0=0, g_t_y0=0; bool g_t_moved=false;
Act g_engaged[sizeof g_btn / sizeof *g_btn];
// Select: opens the radial menu on press (no direct fallback); R+Select = Space.
enum { SEL_IDLE=0, SEL_SPACE, SEL_RADIAL, SEL_CUSTOM };
int g_sel_mode = SEL_IDLE;
Act g_sel_engaged = {A_NONE,0};   // engaged Act while g_sel_mode==SEL_CUSTOM

// ---- aim assist (the `aim` action) — behaviour documented in docs-site/controles.md
// g_aim_refs counts the held buttons bound to `aim`; g_aim_bound is true when
// controls.txt binds it at all (then the sticks run in aim mode in game).
int          g_aim_refs = 0;
bool         g_aim_bound = false, g_aim_lmb = false, g_aim_menu_lmb = false;
pad::Config  g_padcfg;
pad::Assist* g_assist = nullptr;           // built at first use (after controls.txt)
bool         g_assist_active = false;      // the assist currently owns the sticks (in game)
uint32_t     g_pad_lastFrame = 0; int g_pad_stale = 0;

// Every sample since the previous tick (pad_sampler.h): the tick runs about
// once per rendered frame on console, so at 5 fps a single peek missed any
// press shorter than ~200 ms. 64 = the driver's history (~1 s at 60 Hz).
padsmp::Latch      g_btnLatch;
padsmp::TouchLatch g_touchLatch;
struct EffTouch { bool down; int x, y; };       // raw panel coords (0..1919, 0..1087)
EffTouch           g_touch = { false, 0, 0 };
SceCtrlData        g_cbuf[64];
SceTouchData       g_tbuf[64];
uint32_t tick_frame(){ return g_wd_frames ? (uint32_t)*g_wd_frames : 0u; }
// Front touch for this tick, read ONCE and shared by every consumer below
// (script cut-out, keyboard, controls panel, D2 cursor).
void touch_read(uint32_t fr){
    const int n = sceTouchPeek(SCE_TOUCH_PORT_FRONT, g_tbuf, 64);
    if (n < 1) return;                                       // keep the previous state, as before
    static padsmp::TouchSample ts[64], o[64]; static padsmp::Sample st[64];   // input tick: one thread
    for (int i = 0; i < n; ++i)
        ts[i] = padsmp::TouchSample{ g_tbuf[i].timeStamp, g_tbuf[i].reportNum > 0,
                                     g_tbuf[i].report[0].x, g_tbuf[i].report[0].y };
    // order() works on Sample; reuse it on the stamps alone, then apply the
    // same permutation (0 = unusable history: fall back to the newest).
    for (int i = 0; i < n; ++i) st[i] = padsmp::Sample{ ts[i].ts, (uint32_t)i };
    const int no = padsmp::order(st, n);
    if (no == 0) {
        SceTouchData one; memset(&one, 0, sizeof one);
        if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &one, 1) < 1) return;
        const bool d = one.reportNum > 0;
        g_touch.down = g_touchLatch.tick_current(d, one.report[0].x, one.report[0].y, fr);
    } else {
        for (int i = 0; i < no; ++i) o[i] = ts[st[i].bits];
        g_touch.down = g_touchLatch.tick(o, no, fr);
    }
    g_touch.x = g_touchLatch.x(); g_touch.y = g_touchLatch.y();
}

// The overlay only needs publishing when it changes (30 Hz tick, 9 ints).
void overlay_set(const OverlayPub& p){
    static OverlayPub last; static bool have = false;
    if (have && memcmp(&last, &p, sizeof p) == 0) return;
    last = p; have = true; overlay_publish(p);
}
void lmb_update();
// Apply the assist's actions in order, straight onto the shared cursor and
// the shared left-button state (so a bound lclick and the assist cannot drop
// each other's press).
void aim_emit(const pad::Actions& a){
    for (int i = 0; i < a.n; i++) {
        const pad::Action& x = a.v[i];
        switch (x.k) {
            case pad::A_MOVE:  g_cx = (float)x.a; g_cy = (float)x.b; d2vita_inject("move", x.a, x.b); break;
            case pad::A_LDOWN: g_cx = (float)x.a; g_cy = (float)x.b; g_aim_lmb = true;  lmb_update(); break;
            case pad::A_LUP:   g_cx = (float)x.a; g_cy = (float)x.b; g_aim_lmb = false; lmb_update(); break;
            case pad::A_CLICK: g_cx = (float)x.a; g_cy = (float)x.b; d2vita_inject("click", x.a, x.b); break;
        }
    }
}
// Release everything the assist holds (radial menu / keyboard opening, leaving the game).
void pad_leave(){
    if (g_assist && g_assist_active) {
        pad::Actions a; g_assist->leave(a); aim_emit(a); g_assist_active = false;
        g_cx = (float)g_assist->cx(); g_cy = (float)g_assist->cy();
    }
    if (g_aim_lmb) { g_aim_lmb = false; lmb_update(); }
    overlay_set(OverlayPub{});
}
// LEVEL TYPES, not level numbers (see padst::Snapshot::levelType). 1 and 12
// are confirmed on console: Act 1 Town and Act 2 Town. 20/26/29 are the Act
// 3/4/5 towns per LvlTypes.txt and are still unconfirmed on console.
// 0 means unreadable, and is treated as town on purpose: mistaking a dungeon
// for a town only costs the aim assist, while the reverse turns every
// shopkeeper into a target.
bool pad_is_town(uint32_t t){ return t == 0 || t == 1 || t == 12 || t == 20 || t == 26 || t == 29; }
bool pad_is_merc(uint32_t cls){ return cls == 271 || cls == 338 || cls == 359 || cls == 560; }

bool parse_act(const char* v, Act* out){
    ctl::ActSpec a;
    if (!ctl::parse_action(v, &a)) return false;
    *out = Act{a.kind, a.vk};           // ctl::ActKind and the enum above share their values
    return true;
}
uint32_t name_bit(const char* n){ return ctl::button_bit(n); }
// The one path the loader reads. Named once, so the log line below can never
// disagree with the file that was actually opened.
const char* const CTL_PATH = "ux0:data/AOE2/controls.txt";
void load_controls_txt(){
    FILE* f = fopen(CTL_PATH,"r");
    if (!f) {
        // First boot, or the file was deleted: seed a fully-commented
        // reference copy from the VPK (app0:controls.reference.txt) so the
        // player finds real, documented keys under ux0:data/AOE2/ instead
        // of nothing — see docs-site/controles.md. Never overwrites: this
        // whole branch only runs when the fopen("r") just above failed.
        // The default mapping still applies for THIS boot either way; the
        // seeded file (being all comments plus the shipped defaults) takes
        // effect starting next boot.
        FILE* ref = fopen("app0:controls.reference.txt","r");
        if (ref) {
            FILE* out = fopen("ux0:data/AOE2/controls.txt","w");
            if (out) {
                char buf[512]; size_t r;
                while ((r=fread(buf,1,sizeof buf,ref))>0) fwrite(buf,1,r,out);
                fclose(out);
                char m[160];
                snprintf(m, sizeof m,
                         "input: controls.txt absent -> copie de reference app0:controls.reference.txt vers %s", CTL_PATH);
                d2vita_progress(m);
            }
            fclose(ref);
        } else {
            char m[160];
            snprintf(m, sizeof m,
                     "input: controls.txt absent (%s) et pas de reference dans le VPK -> defauts internes", CTL_PATH);
            d2vita_progress(m);
        }
        g_aim_bound = padst::on();
        return;
    }
    // 1024, not 96: an input script (D2SCRIPT) can run several hundred
    // characters, and silently truncating it would launch a different
    // scenario than the one intended.
    char line[1024]; int n=0, bad=0, nlines=0;
    // A bad line is silently DROPPED, not applied — but silent is exactly
    // what confused players pasting a controls.txt from a different branch
    // or build (scheme=, aim=, cone=... keys this parser has never known):
    // the file "did nothing" with no clue why. Every rejected key/value now
    // gets one boot_progress line, capped so a genuinely garbled file can't
    // flood the log the watchdog and bug reports both read.
    constexpr int MAX_WARN = 8;
    // Line rules (cut at '#', split at '=', trim) and the action table are
    // shared with the hook installer's pre-scan: see controls_scan.h.
    bool first = true;
    while (fgets(line,sizeof line,f)) {
        ++nlines;
        char* text = line;
        if (first) { text += ctl::bom_len(line, strlen(line)); first = false; }
        char raw[80]; { snprintf(raw,sizeof raw,"%s",text); char* c=strpbrk(raw,"\r\n#"); if(c)*c=0; char* t=raw; while(*t==' '||*t=='\t')++t; memmove(raw,t,strlen(t)+1); }
        char *k, *v;
        if (!ctl::split_line(text,&k,&v)) continue;
        auto warn=[&](const char* why){
            ++bad;
            if (bad<=MAX_WARN){ char m[160]; snprintf(m,sizeof m,"input: controls.txt ignore \"%s\" (%s)",raw,why); d2vita_progress(m); }
        };
        {
            double d, lo, hi;
            const int nk = ctl::numeric_key(k, v, &d, &lo, &hi);
            if (nk < 0) { char w[64]; snprintf(w,sizeof w,"valeur hors plage %g..%g, defaut garde",lo,hi); warn(w); continue; }
            if (nk > 0) {
                if      (!strcasecmp(k,"orbit"))     g_orbit=(int)d;
                else if (!strcasecmp(k,"sens"))      g_sens=(float)d;
                else if (!strcasecmp(k,"deadzone"))  g_dz=(float)d;
                else if (!strcasecmp(k,"anchor_y"))  g_anchor_y_pm=(int)d;
                else if (!strcasecmp(k,"orbit_min")) g_padcfg.orbitMin=(int)d;
                else if (!strcasecmp(k,"orbit_max")) g_padcfg.orbitMax=(int)d;
                else if (!strcasecmp(k,"cone"))      g_padcfg.coneDeg=(float)d;
                else if (!strcasecmp(k,"hover_h"))   g_padcfg.hoverH=(int)d;
                else if (!strcasecmp(k,"hud_h"))     g_padcfg.hudH=(int)d;
                else if (!strcasecmp(k,"reach"))     g_padcfg.reach=(int)d;
                else if (!strcasecmp(k,"hostile_reach")) g_padcfg.hostileReach=(int)d;
                n++; continue;
            }
        }
        if (!strcasecmp(k,"stick")) {
            if      (!strcasecmp(v,"cursor")||!strcasecmp(v,"pointeur")) g_stick_mode=0;
            else if (!strcasecmp(v,"scroll")||!strcasecmp(v,"defilement")) g_stick_mode=1;
            else if (!strcasecmp(v,"off")||!strcasecmp(v,"none")||!strcasecmp(v,"non")) g_stick_mode=2;
            else { warn("stick: cursor|scroll|off attendu"); continue; }
            n++; continue;
        }
        if (!strcasecmp(k,"diamond")) { if (ctl::parse_switch(v,&g_diamond)) n++; else warn("valeur on/off attendue"); continue; }
        else if (!strcasecmp(k,"l"))        { if(parse_act(v,&g_l_act)) { g_l_user=true; n++; } else warn("action inconnue"); continue; }
        else if (!strcasecmp(k,"r"))        { if(parse_act(v,&g_r_act)) { g_r_user=true; n++; } else warn("action inconnue"); continue; }
        else if (!strcasecmp(k,"select"))   { if(parse_act(v,&g_select_act)) n++; else warn("action inconnue"); continue; }
        bool r_layer = !strncasecmp(k,"r+",2);
        bool l_layer = !r_layer && !strncasecmp(k,"l+",2);
        uint32_t bit = name_bit((r_layer||l_layer)?k+2:k);
        if (!bit) { warn("cle ou bouton inconnu"); continue; }
        Act a; if (!parse_act(v,&a)) { warn("action inconnue"); continue; }
        // Select resolves a valid bit (name_bit knows it) but has no
        // g_btn[] entry: its base action is the dedicated `select=` branch
        // above (which always intercepts the plain form before this point),
        // and it has no combo layer at all — R+Select is hardcoded to
        // Space, never remappable. Without this check, "r+select=" or
        // "l+select=" would match zero g_btn entries and vanish with
        // neither effect nor warning.
        if (bit == B_SELECT) { warn("select ne prend pas de couche r+/l+"); continue; }
        bool matched=false;
        for (size_t i=0;i<sizeof g_btn/sizeof g_btn[0];i++)
            if (g_btn[i].bit==bit) {
                (r_layer?g_btn[i].layer:l_layer?g_btn[i].llayer:g_btn[i].base)=a;
                g_btn_user[i]=true; n++; matched=true;
            }
        if (!matched) warn("bouton sans effet");
    }
    fclose(f);
    g_padcfg.deadzone = g_dz; g_padcfg.sens = g_sens;
    {
        auto isAim=[](const Act& a){ return a.kind==A_AIM; };
        bool any = isAim(g_l_act) || isAim(g_r_act) || isAim(g_select_act);
        for (const BtnMap& m : g_btn) if (isAim(m.base)||isAim(m.layer)||isAim(m.llayer)) any = true;
        g_aim_bound = any && padst::on();
    }
    char m[176];
    if (bad>0) snprintf(m,sizeof m,"input: controls.txt lu %s (%d lignes, %d actives, %d ignorees)",CTL_PATH,nlines,n,bad);
    else       snprintf(m,sizeof m,"input: controls.txt lu %s (%d lignes, %d actives, 0 ignoree)",CTL_PATH,nlines,n);
    d2vita_progress(m);
    // 0 active entries is normal for the shipped reference copy: it is all
    // comments. Say so, instead of leaving the number open to doubt.
    if (n == 0) d2vita_progress("input: controls.txt sans entree active -> defauts appliques");
}
// ---- Which guest are we driving? ---------------------------------------
// controls.txt CANNOT answer this. padst::on() is a test on the FILE, and its
// documented default is "an absent or comment-only file binds aim" -- exactly
// the EMPIRES case. So the AoE map was never applied and the boot log of
// 2026-12-09 said `aim assist actif` and then `pas un jeu D2`, with no
// `map Age of Empires` line at all: Cross stayed R, Circle stayed Shift,
// Square stayed the item assist, and the face buttons did nothing in the game.
// The GUEST answers it instead: a D2 guest publishes a pad state
// (padst::read) from its first drawn frame, a foreign Win32 game never does.
const char* bit_name(uint32_t b){
    switch (b) {
        case B_CROSS: return "Croix"; case B_CIR: return "Rond"; case B_SQR: return "Carre";
        case B_TRI: return "Triangle"; case B_UP: return "haut"; case B_DOWN: return "bas";
        case B_LEFT: return "gauche"; case B_RIGHT: return "droite";
        case B_L: return "L"; case B_R: return "R";
        case B_START: return "Start"; case B_SELECT: return "Select";
    }
    return "bouton";
}
const char* act_text(const Act& a){
    static char kb[24];
    if (a.kind==A_LMB) return "clic gauche";
    if (a.kind==A_RMB) return "clic droit";
    if (a.kind==A_KEY) { snprintf(kb,sizeof kb,"touche 0x%02X",a.vk); return kb; }
    if (a.kind==A_ITEMS) return "assist objets";
    if (a.kind==A_AIM) return "aim";
    return "rien";
}
// Age of Empires button map, applied ONLY to a guest that publishes no pad
// state, and only for a button controls.txt did not set itself.
static BtnMap g_btn_d2[sizeof g_btn / sizeof *g_btn];   // the table to come back to
static bool   g_aoe_l_was_aim = false;
void aoe_apply(){
    memcpy(g_btn_d2, g_btn, sizeof g_btn);
    struct D { uint32_t bit; int kind, vk; };
    static const D T[] = {
        { B_CROSS, A_LMB, 0 }, { B_CIR,   A_LMB, 0 },      // click / confirm / command
        { B_TRI,   A_RMB, 0 }, { B_SQR,   A_KEY, 0x1B },   // Esc = game menu
        { B_UP,    A_KEY, 0x26 }, { B_DOWN,  A_KEY, 0x28 },// arrows: scroll + every menu
        { B_LEFT,  A_KEY, 0x25 }, { B_RIGHT, A_KEY, 0x27 } };
    int n=0;
    for (const D& d : T)
        for (size_t i=0;i<sizeof g_btn/sizeof g_btn[0];i++)
            if (g_btn[i].bit==d.bit && !g_btn_user[i]) {
                g_btn[i].base   = Act{d.kind, d.vk};
                g_btn[i].layer  = Act{A_NONE, 0};
                g_btn[i].llayer = Act{A_NONE, 0};
                ++n;
            }
    // L alone: the aim assist needs the D2 hooks this guest does not have, so
    // it was a dead shoulder button. Left click instead, unless `l=` is set.
    g_aoe_l_was_aim = !g_l_user && g_l_act.kind==A_AIM;
    if (g_aoe_l_was_aim) { g_l_act = Act{A_LMB,0}; ++n; }
    d2vita_progress("input: map Age of Empires (Croix/Rond=clic gauche, Triangle=clic droit, Carre=Echap, croix dir=fleches, L=clic gauche)");
    { char m[80]; snprintf(m,sizeof m,"input: %d boutons remappes (jeu sans etat manette)",n); d2vita_progress(m); }
}
void aoe_revert(){
    memcpy(g_btn, g_btn_d2, sizeof g_btn);
    if (g_aoe_l_was_aim) { g_l_act = Act{A_AIM,0}; g_aoe_l_was_aim=false; }
    d2vita_progress("input: etat manette D2 vu -> table D2 restauree");
}
// 0 = undecided, 1 = D2 table, 2 = Age of Empires map.
static int g_guest = 0;
void guest_profile_tick(){
    static uint64_t t0 = 0;
    if (!t0) t0 = d2vita_now_us();
    // Once the guest is identified as Age of Empires (g_guest == 2) there is no
    // D2 pad snapshot to find: stop probing D2 memory on every tick.
    if (!g_padst_seen && g_guest != 2) { padst::Snapshot probe; if (padst::read(probe)) g_padst_seen = true; }
    if (g_guest == 0) {
        if (g_padst_seen) g_guest = 1;                       // D2: its own table stays
        // 3 s of WALL CLOCK, not of ticks. The tick runs only when the guest
        // pumps, so `g_itick > 90` took 46 s on EMPIRES (log of 2026-12-09:
        // input init at 56 s, `map Age of Empires` at 102 s) and every press
        // before that used the D2 table: the buttons looked dead.
        else if (g_itick >= 10 && d2vita_now_us() - t0 > 3000000ull) { g_guest = 2; aoe_apply(); }
    } else if (g_guest == 2 && g_padst_seen) { aoe_revert(); g_guest = 1; }
}
// ---- Controls panel (title screen): ced::Settings <-> the live globals -----
// Row order of ced::row_def(): L, R, Select, then the g_btn[] buttons.
uint32_t ch_row_bit(int r){ return ctl::button_bit(ced::row_def(r).key); }
double ch_tune_get(const char* k){
    if (!strcmp(k,"cone"))          return g_padcfg.coneDeg;
    if (!strcmp(k,"hostile_reach")) return g_padcfg.hostileReach;
    if (!strcmp(k,"reach"))         return g_padcfg.reach;
    if (!strcmp(k,"hover_h"))       return g_padcfg.hoverH;
    if (!strcmp(k,"hud_h"))         return g_padcfg.hudH;
    if (!strcmp(k,"diamond"))       return g_diamond ? 1.0 : 0.0;
    if (!strcmp(k,"sens"))          return g_sens;
    if (!strcmp(k,"deadzone"))      return g_dz;
    if (!strcmp(k,"orbit_min"))     return g_padcfg.orbitMin;
    if (!strcmp(k,"orbit_max"))     return g_padcfg.orbitMax;
    if (!strcmp(k,"orbit"))         return g_orbit;
    if (!strcmp(k,"anchor_y"))      return g_anchor_y_pm;
    return 0.0;
}
void ch_tune_set(const char* k, double v){
    if      (!strcmp(k,"cone"))          g_padcfg.coneDeg=(float)v;
    else if (!strcmp(k,"hostile_reach")) g_padcfg.hostileReach=(int)v;
    else if (!strcmp(k,"reach"))         g_padcfg.reach=(int)v;
    else if (!strcmp(k,"hover_h"))       g_padcfg.hoverH=(int)v;
    else if (!strcmp(k,"hud_h"))         g_padcfg.hudH=(int)v;
    else if (!strcmp(k,"diamond"))       g_diamond = v != 0.0;
    else if (!strcmp(k,"sens"))          g_sens=(float)v;
    else if (!strcmp(k,"deadzone"))      g_dz=(float)v;
    else if (!strcmp(k,"orbit_min"))     g_padcfg.orbitMin=(int)v;
    else if (!strcmp(k,"orbit_max"))     g_padcfg.orbitMax=(int)v;
    else if (!strcmp(k,"orbit"))         g_orbit=(int)v;
    else if (!strcmp(k,"anchor_y"))      g_anchor_y_pm=(int)v;
}
void ch_gather(ced::Settings& o){
    memset(&o,0,sizeof o);
    o.b[0][0]={g_l_act.kind,g_l_act.vk}; o.b[1][0]={g_r_act.kind,g_r_act.vk}; o.b[2][0]={g_select_act.kind,g_select_act.vk};
    for (int r=3;r<ced::NROW;++r)
        for (const BtnMap& m : g_btn) if (m.bit==ch_row_bit(r)) {
            o.b[r][ced::S_PLAIN]={m.base.kind,m.base.vk};
            o.b[r][ced::S_R]={m.layer.kind,m.layer.vk};
            o.b[r][ced::S_L]={m.llayer.kind,m.llayer.vk};
        }
    for (int i=0;i<ced::NTUNE;++i) if (ced::tune(i).type!=ced::T_HEAD) o.v[i]=ch_tune_get(ced::tune(i).key);
}
void ch_apply(const ced::Settings& s){
    g_l_act={s.b[0][0].kind,s.b[0][0].vk}; g_r_act={s.b[1][0].kind,s.b[1][0].vk};
    g_select_act={s.b[2][0].kind,s.b[2][0].vk};
    for (int r=3;r<ced::NROW;++r)
        for (BtnMap& m : g_btn) if (m.bit==ch_row_bit(r)) {
            if (!ced::cell_lock(r,ced::S_PLAIN)) m.base={s.b[r][ced::S_PLAIN].kind,s.b[r][ced::S_PLAIN].vk};
            if (!ced::cell_lock(r,ced::S_R))     m.layer={s.b[r][ced::S_R].kind,s.b[r][ced::S_R].vk};
            if (!ced::cell_lock(r,ced::S_L))     m.llayer={s.b[r][ced::S_L].kind,s.b[r][ced::S_L].vk};
        }
    for (int i=0;i<ced::NTUNE;++i) if (ced::tune(i).type!=ced::T_HEAD) ch_tune_set(ced::tune(i).key,s.v[i]);
    g_padcfg.deadzone=g_dz; g_padcfg.sens=g_sens;
    // The assist copies its Config when built: drop it so the next game rebuilds it.
    // (On the title screen it is never active; if it somehow is, leave it alone.)
    if (g_assist && !g_assist_active) { delete g_assist; g_assist=nullptr; }
    g_aim_bound = ced::aim_bound(s) && padst::on();
}
ced::Settings g_ch_def;      // the built-in defaults, captured before controls.txt is read
std::string ch_read_file(const char* path){
    std::string in;
    if (FILE* f = fopen(path,"rb")) {
        char buf[1024]; size_t r;
        while ((r=fread(buf,1,sizeof buf,f))>0) in.append(buf,r);
        fclose(f);
    }
    return in;
}
const char* const CH_CONTROLS_PATH = "ux0:data/AOE2/controls.txt";
const char* const CH_ENV_PATH      = "ux0:data/AOE2/env.txt";
void ch_open(){
    ced::State& s = g_ch;
    ced::init(s);
    ch_gather(s.cur);
    s.def = g_ch_def;
    ced::env_defaults(s.cur); ced::env_defaults(s.def);
    ced::env_parse(ch_read_file(CH_ENV_PATH), s.cur);   // env.txt's own text: it is only read at boot
    s.base = s.cur;
    s.open = 1;
}
bool ch_write_file(const char* path, const std::string& text){
    const std::string tmp = std::string(path) + ".tmp";
    if (FILE* f = fopen(tmp.c_str(),"wb")) {
        const bool ok = fwrite(text.data(),1,text.size(),f)==text.size();
        const bool cl = fclose(f)==0;
        if (ok && cl && rename(tmp.c_str(),path)==0) return true;
        remove(tmp.c_str());
    }
    // rename can refuse to replace an existing file on this FS: write in place instead.
    FILE* f = fopen(path,"wb");
    if (!f) return false;
    const bool ok = fwrite(text.data(),1,text.size(),f)==text.size();
    return fclose(f)==0 && ok;
}
// Closing: write only what changed back into controls.txt and env.txt, comments intact.
void ch_save_and_close(){
    ced::State& s = g_ch;
    char m[96];
    ced::KV kv[64]; const int n = ced::diff(s, kv, 64);
    if (n > 0) {
        if (ch_write_file(CH_CONTROLS_PATH, ced::merge(ch_read_file(CH_CONTROLS_PATH), kv, n))) snprintf(m,sizeof m,"input: panneau reglages enregistre (%d reglages)",n);
        else snprintf(m,sizeof m,"input: panneau reglages: ecriture de controls.txt impossible");
        d2vita_progress(m);
    }
    ced::KV ev[32]; const int ne = ced::env_diff(s, ev, 32);
    if (ne > 0) {
        if (ch_write_file(CH_ENV_PATH, ced::env_merge(ch_read_file(CH_ENV_PATH), ev, ne))) snprintf(m,sizeof m,"input: panneau reglages: env.txt enregistre (%d options)",ne);
        else snprintf(m,sizeof m,"input: panneau reglages: ecriture de env.txt impossible");
        d2vita_progress(m);
    }
    s.open = 0;
}
// stick=scroll: the left stick acts like the arrow keys, so the game scrolls
// its own map or camera. Hold applies, release lifts: the same edge model as
// a real keyboard, and no key is left down when the stick returns to centre.
void stick_scroll(float lx, float ly){
    static const struct { int vk; } T[4] = { {0x25}, {0x27}, {0x26}, {0x28} };   // left right up down
    const bool want[4] = { lx < -g_dz, lx > g_dz, ly < -g_dz, ly > g_dz };
    for (int i = 0; i < 4; ++i) {
        const uint32_t bit = 1u << i;
        if (want[i] && !(g_scroll_on & bit)) { d2vita_inject("keydown", T[i].vk, 0); g_scroll_on |= bit; }
        else if (!want[i] && (g_scroll_on & bit)) { d2vita_inject("keyup", T[i].vk, 0); g_scroll_on &= ~bit; }
    }
}
void scroll_release_all(){
    static const int VK[4] = {0x25, 0x27, 0x26, 0x28};
    for (int i = 0; i < 4; ++i)
        if (g_scroll_on & (1u << i)) { d2vita_inject("keyup", VK[i], 0); g_scroll_on &= ~(1u << i); }
}
// True while the just-pressed button holds the pointer still. Age of Empires
// reads a move with MK_LBUTTON as a drag, so this keeps a TAP a tap. It lasts
// D2_TAPGRIP ms (default 150, 0 = off); a longer hold still drags normally.
bool tap_grip(){
    static const int64_t gripUs = []{ const char* e = std::getenv("D2_TAPGRIP");
        return e ? (int64_t)atoi(e) * 1000 : 150000; }();
    if (!g_lmb_sent || !g_clickUs || gripUs <= 0) return false;
    const uint64_t now = d2vita_now_us();
    return now > g_clickUs && (int64_t)(now - g_clickUs) < gripUs;
}
// Pixels of stick travel that a press may make and still count as a tap
// (D2_CLICKDRAG, default 8; 0 = any movement is a drag).
float click_drag_px(){
    static float v = -1.f;
    if (v < 0.f) { const char* e = std::getenv("D2_CLICKDRAG");
                   v = e ? (float)atof(e) : 8.f; if (v < 0.f) v = 0.f; }
    return v;
}
void lmb_update(){
    bool want = g_lmb_stick || g_lmb_btn || g_ia_lmb || g_aim_lmb || g_aim_menu_lmb;
    if (want && !g_lmb_sent){ g_clickUs = d2vita_now_us();
        g_clickX = (int)g_cx; g_clickY = (int)g_cy; g_clickTravel = 0.f;
        d2vita_inject("ldown",g_clickX,g_clickY); g_lmb_sent=true;
        kb_open_for_edit_hit(g_clickX, g_clickY);   // click in the name field reopens the keyboard
        // Say the click went out, at which point. The 2026-12-09 log could not
        // tell "the button sent no click" from "the game ignored the click".
        // This used to be Diablo II only (g_guest==2); Age of Empires needed it
        // for the campaign list, where a click changes no highlight, so it now
        // covers every guest. 24 lines, then quiet; D2_CLICKLOG=0 silences it.
        { static const bool on = []{ const char* e = std::getenv("D2_CLICKLOG");
              return !(e && e[0] == '0'); }();
          if (on) { static int n = 0; if (n < 24) { ++n; char m[96];
              snprintf(m,sizeof m,"input: clic gauche a %d,%d",(int)g_cx,(int)g_cy);
              d2vita_progress(m); } } } }
    else if (!want && g_lmb_sent){
        // A SHORT press releases where it started: the same point the guest got
        // on WM_LBUTTONDOWN. The stick may have travelled since (the port keeps
        // moving the pointer while the button is held), and a release far from
        // the press is a drag to Age of Empires, not a selection.
        const bool shortTap = g_clickUs && d2vita_now_us() - g_clickUs < 400000ull;
        // The 400 ms rule is measured in TICK time, and the tick can be 0.8 s
        // apart when EMPIRES pumps its messages in one burst (`7 ticks en
        // 5638 ms` in the 2026-12-12 log). Every real tap was therefore
        // recorded as a long press, released at the CURRENT pointer, i.e. as a
        // drag: the selection box opened and the villager was never selected.
        // So a press that did not move the pointer is a tap wherever it ends.
        // D2_CLICKDRAG px: travel that still counts as "did not move" (8).
        const bool stillTap = g_clickTravel < click_drag_px();
        const bool atPress = shortTap || stillTap;
        d2vita_inject("lup", atPress ? g_clickX : (int)g_cx, atPress ? g_clickY : (int)g_cy);
        g_lmb_sent=false; g_clickUs=0; g_clickTravel=0.f; }
}
void do_press(const Act& a){
    if      (a.kind==A_LMB){ g_lmb_btn=true; lmb_update(); }
    else if (a.kind==A_RMB){ if(!g_rmb_sent){ d2vita_inject("rdown",(int)g_cx,(int)g_cy); g_rmb_sent=true; } }
    else if (a.kind==A_KEY)  d2vita_inject("keydown",a.vk,0);
    else if (a.kind==A_AIM)  ++g_aim_refs;
    else if (a.kind==A_ITEMS){
        if (g_ia_refs++==0){
            d2vita_inject("keydown",0x12,0);
            g_ia.reset(g_in_hz/8 < 3 ? 3 : g_in_hz/8);
        }
    }
}
void do_release(const Act& a){
    if      (a.kind==A_LMB){ g_lmb_btn=false; lmb_update(); }
    else if (a.kind==A_RMB){ if(g_rmb_sent){ d2vita_inject("rup",(int)g_cx,(int)g_cy); g_rmb_sent=false; } }
    else if (a.kind==A_KEY)  d2vita_inject("keyup",a.vk,0);
    else if (a.kind==A_AIM){ if (g_aim_refs>0) --g_aim_refs; }
    else if (a.kind==A_ITEMS){
        if (g_ia_refs>0 && --g_ia_refs==0){
            d2vita_inject("keyup",0x12,0);
            g_ia.reset(0); g_ia_lmb=false; g_ia_cross_owned=false; g_ia_l_owned=false; lmb_update();
        }
    }
}
// Ground-item labels and the game's own hover report, read straight from the
// guest (see docs: label table Game+0x3c54a0, hover globals Game+0x3a6a78..).
// The array holds the previous frame's labels — the game refills it while it
// draws with Alt held — the same one-frame lag any hover has.
int ia_read(d2rt::Cpu* cpu, d2ia::Label* out, d2ia::Hover* h){
    *h = d2ia::Hover{false,0,0};
    if (!cpu || !g_114 || !g_d2base) return 0;
    uint32_t sv=0, sid=0, sty=0, cnt=0;
    cpu->read(g_d2base+0x003a6a94u,&sv,4);
    cpu->read(g_d2base+0x003a6a78u,&sid,4);
    cpu->read(g_d2base+0x003a6a8cu,&sty,4);
    *h = d2ia::Hover{sv!=0, sty, sid};
    cpu->read(g_d2base+0x003c54a0u,&cnt,4);
    if (cnt > (uint32_t)d2ia::MAX_LABELS) cnt = d2ia::MAX_LABELS;
    int n=0;
    for (uint32_t i=0;i<cnt;i++){
        uint32_t e[5];
        if (!cpu->read(g_d2base+0x003c54a8u+i*0x120u,e,sizeof e) || !e[4]) continue;
        uint32_t id=0;
        if (!cpu->read(e[4]+0xcu,&id,4)) continue;
        d2ia::Label L{(int32_t)e[0],(int32_t)e[1],(int32_t)e[2],(int32_t)e[3],id};
        if (L.x2>L.x1 && L.y2>L.y1) out[n++]=L;
    }
    return n;
}
// Front touch: absolute cursor; a brief still tap = full left click.
// allowMove=false: the cursor position is tracked but no move is injected
// (the aim assist owns the cursor while it holds an interaction).
void touch_tick(bool allowMove, bool* moved){
    {
        if (g_touch.down){
            int tx=0, ty=0; pad_to_game(g_touch.x, g_touch.y, &tx, &ty);
            if (g_t_at<0){ g_t_at=g_itick; g_t_x0=tx; g_t_y0=ty; g_t_moved=false; }
            if (std::abs(tx-g_t_x0)>10||std::abs(ty-g_t_y0)>10) g_t_moved=true;
            g_t_x=tx; g_t_y=ty;
            if (allowMove){ g_cx=(float)tx; g_cy=(float)ty; *moved=true; }
        } else if (g_t_at>=0){
            if (g_itick-g_t_at<g_tap_ticks && !g_t_moved) {
                d2vita_inject("click",g_t_x,g_t_y);
                kb_open_for_edit_hit(g_t_x, g_t_y);
                // One line per second: a tap that the pad never shows can then
                // be told from one the guest ignored.
                static uint64_t lastTap=0; const uint64_t nowT=d2vita_now_us();
                if (!lastTap || nowT-lastTap>=1000000ull){ lastTap=nowT; char mt[96];
                    snprintf(mt,sizeof mt,"input: tactile -> clic gauche a %d,%d (jeu %dx%d)",
                             g_t_x,g_t_y,(int)g_game_w,(int)g_game_h);
                    d2vita_progress(mt); }
            }
            g_t_at=-1;
        }
    }
}
// Aim assist tick, run only when controls.txt binds `aim`. Returns true when
// the assist owns the sticks this tick (in game); false = out of game, the
// plain stick handling runs (menus, character select). *walking: the left
// stick is walking; *curMoved: the assist moved the cursor this tick.
bool aim_tick(const SceCtrlData& cd, bool aimHeld, bool* walking, bool* curMoved, pad::Target* tgt){
    *walking = false; *curMoved = false; *tgt = pad::Target{};
    padst::Snapshot s;
    if (!padst::read(s)) return false;
    if (s.frame == g_pad_lastFrame) { if (g_pad_stale < 1000) ++g_pad_stale; }
    else { g_pad_stale = 0; g_pad_lastFrame = s.frame; }
    const bool inGame = s.inGame && g_pad_stale < 20;          // camera hook silent ~0.7 s = not in game
    if (!inGame) { pad_leave(); return false; }
    if (!g_assist) g_assist = new pad::Assist(g_padcfg);
    g_assist_active = true;

    pad::View v; v.w = g_game_w; v.h = g_game_h;
    v.playerFx = s.playerFx; v.playerFy = s.playerFy; v.viewX = s.viewX; v.viewY = s.viewY;
    pad::Ctx x; x.inGame = true; x.frame = s.frame;
    static const int panels[] = { 1, 2, 4, 8, 9, 0x0C, 0x0E, 0x14, 0x19, 0x1A, 0x21, 0x24 };
    for (int p : panels) if (s.uiVars[p]) x.panelOpen = true;
    x.selValid = s.selValid; x.selId = s.selId; x.selType = s.selType;
    const bool town = pad_is_town(s.levelType);

    static pad::Unit units[padst::MAX_UNITS]; int n = 0;
    for (int i = 0; i < s.nUnits && n < padst::MAX_UNITS; i++) {
        const padst::Unit& q = s.units[i];
        // Never box/target ourselves -- EXCEPT once we are a corpse. Getting
        // our gear back is the whole point, and we do not know yet whether
        // the body reuses the player's unit id or gets one of its own, so
        // handle both: skip the LIVING player only. Modes 0/12/17 are the
        // death and dead animations.
        const bool corpseMode = (q.mode == 0 || q.mode == 12 || q.mode == 17);
        if (q.type == 0 && q.id == s.playerId && !corpseMode) continue;
        if (q.type == 3) continue;                                     // missiles
        pad::Unit& o = units[n]; o = pad::Unit{};
        o.id = q.id; o.type = q.type; o.cls = q.cls;
        pad::world_to_screen(v, q.fx, q.fy, &o.sx, &o.sy);
        if (q.type == 1) {
            const bool alive = q.mode != 0 && q.mode != 12;             // 0 = dying, 12 = dead
            const bool ours  = q.ownerType == 0 && q.ownerId != 0 && q.ownerId == s.playerId;   // ownerType 0 = owned by a PLAYER
            o.hostile  = alive && !town && !ours && !pad_is_merc(q.cls) && pad::game_targetable(q.flags);
            // Town NPCs, filtered by the same targetable bit. The console log
            // of 21/09 split Lut Gholein's type-1 units cleanly in two:
            // classes 175/199/201/202/331 carry bit 1 (real, clickable NPCs)
            // and 195/196/203 do not (decorative passers-by). Offering the
            // latter is what made some townspeople impossible to click.
            // NOT applied to `hostile` above: no combat evidence yet, and
            // being wrong about a monster costs the whole fight.
            o.interact = alive && town && (q.flags & 0x00200002u) == 0x00000002u;
            o.selectable = o.interact;
        } else if (q.type == 0) {
            // A body on the ground. Gated on the same targetable bit as
            // everything else, so a living player standing next to us in a
            // multiplayer game is not mistaken for loot.
            o.interact   = corpseMode && (q.flags & 0x00200002u) == 0x00000002u;
            o.selectable = o.interact;
            o.ownCorpse  = o.interact;
        } else if (q.type == 2) {
            // Ask the GAME whether this object can be hovered at all, instead
            // of offering every torch and shadow and learning the hard way.
            // UNITFLAG_TARGETABLE, maintained from ObjectTxt.Selectable for
            // the object's current mode -- which is also why a looted chest
            // stops being offered once it is open.
            // Game+0x66870 requires BOTH: bit 1 set, and bit 21 clear. Bit 21
            // is a suppression bit whose setter was not located, so it is
            // mirrored rather than assumed clear -- one extra AND for a
            // condition the game really does test.
            o.interact   = true;                       // reachable by pointing at it
            o.selectable = (q.flags & 0x00200002u) == 0x00000002u;   // offered by proximity
        }
        else if (q.type == 4) { o.interact = true; o.selectable = true; }   // ground items
        else if (q.type == 5) { o.interact = true; o.selectable = false; }   // level exits
        ++n;
    }
    pad::Ctl c;
    c.lx = (cd.lx - 128) / 128.f; c.ly = (cd.ly - 128) / 128.f;
    c.rx = (cd.rx - 128) / 128.f; c.ry = (cd.ry - 128) / 128.f;
    c.aim = aimHeld;

    pad::Actions a; g_assist->tick(c, x, v, units, n, a);
    aim_emit(a);
    *curMoved = a.n > 0;
    g_cx = (float)g_assist->cx(); g_cy = (float)g_assist->cy();
    *tgt = g_assist->target();
    *walking = g_assist->walk().pushed;

    return true;
}
// Stick navigation on the virtual keyboard: D2_KBDSTICK=0 keeps the d-pad
// alone. Read once.
int kb_stick_on(){
    static int on = -1;
    if (on < 0){ const char* e = getenv("D2_KBDSTICK");
                 on = (e && *e && strcmp(e,"0")==0) ? 0 : 1; }
    return on;
}
// Ouverture du clavier (automatique ou R+Triangle), D2_KBSIMPLE lu une fois.
void kb_open_now(){
    if (g_kb_simple < 0){ const char* e=getenv("D2_KBSIMPLE"); g_kb_simple = (e&&*e&&strcmp(e,"0"))?1:0; }
    d2kb::open_kb(g_kb, g_kb_simple);
    g_kb_edit_hwnd = (g_guest == 2 && wx86_child_focus) ? wx86_child_focus() : 0u;
    static int nbox = 0; if (nbox < 8 && g_kb_edit_hwnd) { ++nbox; char m[128];
        std::snprintf(m, sizeof m, "clavier: champ actif 0x%08x", g_kb_edit_hwnd);
        d2vita_progress(m); }
}
} // namespace

// ---- 60 Hz pad sampler (its own thread) ------------------------------------
// The input tick above runs only when the GUEST pumps messages: PeekMessageA,
// GetMessageA's empty-queue loop, and the per-frame body. In EMPIRES' menus the
// guest pumps a few times a second, and sceCtrlPeek read in the tick therefore
// saw the pad a few times a second. The driver holds ~64 samples (~1 s at
// 60 Hz), so every press and release made inside a longer gap was simply not
// there any more: the 2026-12-09 log shows `input: pad` lines 8-9 s apart.
// This thread reads the pad at the hardware rate into a lock-free ring, so the
// tick replays EVERY transition, however slowly the guest pumps. One writer
// (this thread), one reader (the guest thread); the head index publishes.
constexpr int      PAD_RING = 256;                // ~4 s of samples at 60 Hz
struct PadSample { uint64_t ts; uint32_t bits; uint8_t lx, ly, rx, ry; };
PadSample         g_padRing[PAD_RING];
volatile uint32_t g_padHead = 0;                  // samples written so far
volatile int      g_padThreadOn = 0;              // 1 = the ring is the pad source
SceCtrlData       g_padLast;                      // newest state (kept between ticks)
uint32_t          g_padRaw = 0;                   // newest RAW buttons (never latched)

static void pad_last_center(){
    memset(&g_padLast, 0, sizeof g_padLast);
    g_padLast.lx = g_padLast.ly = g_padLast.rx = g_padLast.ry = 128;
}
static void pad_push(const SceCtrlData& c){
    const uint32_t h = g_padHead;
    PadSample& s = g_padRing[h % PAD_RING];
    s.ts = c.timeStamp; s.bits = c.buttons;
    s.lx = c.lx; s.ly = c.ly; s.rx = c.rx; s.ry = c.ry;
    __sync_synchronize();
    g_padHead = h + 1u;                           // publish
}
// ---- pointer travel accumulated at the PAD rate -----------------------------
// The input tick only runs when the guest pumps messages: this run's own log
// says `6 ticks en 12697 ms`, then `37 ticks en 5183 ms` — 0.5 to 7 Hz. The
// left stick was integrated THERE, so one tick moved the pointer by a whole
// g_sens step (18 px) whatever the real time since the last tick: chunky
// jumps, and a pointer that lags the stick. The 60 Hz sampler now accumulates
// the travel in 1/256 px, using the real time between two samples, and the
// tick applies the sum. Speed no longer depends on how often the guest pumps.
// One writer per variable still holds: the sampler writes only the
// accumulators, the tick alone writes g_cx/g_cy.
static volatile int32_t g_ptrAccX = 0, g_ptrAccY = 0;
static int32_t g_ptrRemX = 0, g_ptrRemY = 0;   // tick-side sub-pixel remainder
static volatile int g_ptrAccOn = 1;            // 0 = the pointer is not stick-driven
static volatile int g_ptrFollowMoved = 0;      // the 60 Hz path moved the pointer
// ---- the pointer follows the stick at the PAD rate (D2_CURSOR_FOLLOW) ------
// The travel below used to be integrated in the input tick, which runs only
// when the guest pumps -- and EMPIRES pumps in one burst, so its own log says
// `7 ticks en 5638 ms`. Everything that waited for the tick stepped ~1.2 times
// a second: the arrow jumped (up to the D2_CURSOR_CAP limit, the rest thrown
// away) and a click could carry a position a second old. With this on the
// sampler applies the travel itself, 60 times a second, straight into
// g_cx/g_cy -- and it stays the ONLY writer, because the tick stops
// integrating when the knob is on. The tick still injects WM_MOUSEMOVE and the
// click, both with the current position.
// D2_CURSOR_FOLLOW=0 restores the tick-side integration, unchanged.
bool ptr_follow_on(){
    static const int v = []{ const char* e = std::getenv("D2_CURSOR_FOLLOW");
                             return !(e && e[0] == '0'); }();
    return v != 0;
}
// The game's scroll border in px, published every tick by aoe_scroll_band().
// The 60 Hz sampler below runs BETWEEN ticks and publishes its position to the
// guest's GetCursorPos at once (wx86_set_cursor): it used to walk the pointer
// straight into the border while the stick was pushed, so FUN_004b2e00 kept
// scrolling the map into the black out-of-map corner (the 20:15 log: cursor
// 566,479, clamp line 115 s). The guard now lives in BOTH writers, and only
// here it also covers the moments between two ticks. 0 = no guard (D2).
static int g_scrollBandGuard = 0;
static void scroll_guard_xy(float* x, float* y){
    const int b = __atomic_load_n(&g_scrollBandGuard, __ATOMIC_RELAXED);
    if (b <= 0) return;
    const float lo = (float)(b + 2);
    const float hx = (float)(g_game_w - 1 - b - 2), hy = (float)(g_game_h - 1 - b - 2);
    if (*x < lo) *x = lo; if (hx > lo && *x > hx) *x = hx;
    if (*y < lo) *y = lo; if (hy > lo && *y > hy) *y = hy;
}
// 2026-12-16 14:28 log: at match start the game called SetCursorPos(0,0)
// (game cursor blit 59 s: dst=(0,0) curseur=0,0) while the port pointer was
// at 557,474. A cursor at (0,0) sits inside the game's scroll border, so
// FUN_004b2e00 panned the view into the black corner at once. This hook lets
// the SetCursorPos shim (win32_shims_window.cpp, weak call) keep any cursor
// the GAME sets out of that border, using the band the tick published.
extern "C" int d2vita_cursor_band_clamp(uint32_t* x, uint32_t* y){
    const int b = __atomic_load_n(&g_scrollBandGuard, __ATOMIC_RELAXED);
    if (b <= 0 || !x || !y) return 0;
    const float lo = (float)(b + 2);
    const float hx = (float)(g_game_w - 1 - b - 2), hy = (float)(g_game_h - 1 - b - 2);
    float fx = (float)*x, fy = (float)*y;
    if (fx < lo) fx = lo; if (hx > lo && fx > hx) fx = hx;
    if (fy < lo) fy = lo; if (hy > lo && fy > hy) fy = hy;
    if ((int)fx == (int)*x && (int)fy == (int)*y) return 0;
    *x = (uint32_t)fx; *y = (uint32_t)fy; return 1;
}
// Left-stick edge scroll (2026-12-16). The guard above keeps the POINTER out
// of the game's scroll border, so pushing the stick into an edge no longer
// scrolls the map at all (the player: "dpad moves screen but left stick does
// not scroll"). Fix: when the guard clips the stick's motion, the stick is
// pushing against that border -> hold the game's own arrow key for that side
// (FUN_004b3140 reads GetKeyboardState, the same path the d-pad uses). The
// sampler stores the 4 side bits; the tick presses/releases the keys.
// 1 left, 2 right, 4 up, 8 down. D2_STICK_EDGE=0 turns it off.
static uint32_t g_edgeScroll = 0;
static int g_aoeInGame = 0;          // game state word in 4..7 (the gate of FUN_004b2e00)
static bool stick_edge_on(){
    static const int v = []{ const char* e = std::getenv("D2_STICK_EDGE");
                             return !(e && e[0] == '0'); }();
    return v != 0;
}
static void edge_keys_apply(uint32_t want){
    static const int VK[4] = {0x25, 0x27, 0x26, 0x28};   // left right up down
    static int nlog = 0;
    for (int i = 0; i < 4; ++i) {
        const uint32_t bit = 1u << i;
        if ((want & bit) && !(g_scroll_on & bit)) {
            d2vita_inject("keydown", VK[i], 0); g_scroll_on |= bit;
            if (nlog < 6) { ++nlog; char m[96];
                std::snprintf(m, sizeof m, "input: bord du stick -> touche 0x%02x (defilement)", VK[i]);
                d2vita_progress(m); }
        }
        else if (!(want & bit) && (g_scroll_on & bit)) { d2vita_inject("keyup", VK[i], 0); g_scroll_on &= ~bit; }
    }
}
void ptr_follow_step(float dx, float dy){
    const float sc = g_game_w / 800.f;             // the factor the tick applied
    // AoE2 has no known scroll-band/state offsets (aoe_scroll_band finds
    // nothing), so the guard is off there (band 0). In that case clamp the
    // pointer 1 px inside the screen edge and treat a push past the edge as
    // edge scroll: pushing the stick into a screen border holds the game's own
    // arrow key. Without this the left stick only moved the pointer and the
    // map never scrolled (player report on EMPIRES2.EXE).
    const int bandNow = __atomic_load_n(&g_scrollBandGuard, __ATOMIC_RELAXED);
    const float lim = bandNow > 0 ? 0.f : 1.f;
    // Raw (unclamped) position first: the clamp below is what clips, so the
    // edge test must compare the clamped result with the RAW request.
    const float ux = g_cx + dx * sc, uy = g_cy + dy * sc;
    float nx = ux, ny = uy;
    if (nx < lim) nx = lim; if (nx > g_game_w - 1 - lim) nx = (float)(g_game_w - 1) - lim;
    if (ny < lim) ny = lim; if (ny > g_game_h - 1 - lim) ny = (float)(g_game_h - 1) - lim;
    scroll_guard_xy(&nx, &ny);
    uint32_t edge = 0;
    // AoE1 gates on its game state word; AoE2 has none here, so the gate is
    // "the guest paints its own cursor" (ddraw_guest_pointer): false in the
    // menus, true from the first in-game frames on.
    const bool inGame = __atomic_load_n(&g_aoeInGame, __ATOMIC_RELAXED) ||
                        (ddraw_guest_pointer && ddraw_guest_pointer());
    if (stick_edge_on() && inGame) {
        if (dx < 0.f && nx > ux + 0.01f) edge |= 1u;   // clipped left
        if (dx > 0.f && nx < ux - 0.01f) edge |= 2u;   // right
        if (dy < 0.f && ny > uy + 0.01f) edge |= 4u;   // up
        if (dy > 0.f && ny < uy - 0.01f) edge |= 8u;   // down
    }
    __atomic_store_n(&g_edgeScroll, edge, __ATOMIC_RELAXED);
    if ((int)nx == (int)g_cx && (int)ny == (int)g_cy) return;
    g_cx = nx; g_cy = ny;
    if (g_lmb_sent) g_clickTravel += std::fabs(dx) + std::fabs(dy);   // a drag, not a tap
    g_ptrFollowMoved = 1;
    // The guest reads its pointer with GetCursorPos (proven: FUN_00507720 calls
    // it once per frame and clamps it to the view), so publish the position now
    // instead of at the next tick: a click then lands where the arrow is.
    wx86_set_cursor((uint32_t)g_cx, (uint32_t)g_cy);
}
// Travel carried from the sampler to ONE tick, in 1/256 px. A tick can be
// 0.5 to 9 s apart (the guest pumps when it likes), so "one second of travel"
// let a single tick move the pointer by up to 540 px: the 2026-12-11 log shows
// steps of 70 to 150 px (`stick -> 355,232` then `404,293` then `137,591`),
// which is the glitchy cursor the player reported. A real mouse never replays
// a frozen second: motion the pump did not consume is LOST.
//
// Two knobs, both read once:
//  * D2_CURSOR_CAP px: the longest step one tick may apply (default 128,
//    0 = the old one-second rule). A fixed small value (32) made the pointer
//    crawl when the guest pumped at 0.5 Hz, so the limit is now per tick only.
//  * D2_CURSOR_PPS px/s: the travel a tick EARNS for the real time since the
//    last tick (default g_sens*30, the port's own stick speed). A 70 ms tick
//    takes only what the stick really made, so the arrow follows the stick
//    instead of jumping; a 2 s tick is bounded by the cap, and the rest of its
//    stale travel is dropped.
static int32_t ptr_cap256(){
    static int32_t v = -1;
    if (v < 0) {
        const char* e = std::getenv("D2_CURSOR_CAP");
        const float px = e ? (float)atof(e) : 128.f;
        v = px <= 0.f ? (int32_t)(g_sens * 30.f * 256.f) : (int32_t)(px * 256.f);
    }
    return v;
}
static float ptr_pps(){
    static float v = -1.f;
    if (v < 0.f) {
        const char* e = std::getenv("D2_CURSOR_PPS");
        const float p = e ? (float)atof(e) : 0.f;
        v = p > 0.f ? p : g_sens * 30.f;
    }
    return v;
}
static inline void ptr_accum_add(int32_t dx256, int32_t dy256){
    const int32_t cap = ptr_cap256();
    int32_t x = __atomic_load_n(&g_ptrAccX, __ATOMIC_RELAXED) + dx256;
    int32_t y = __atomic_load_n(&g_ptrAccY, __ATOMIC_RELAXED) + dy256;
    if (x >  cap) x =  cap; if (x < -cap) x = -cap;
    if (y >  cap) y =  cap; if (y < -cap) y = -cap;
    __atomic_store_n(&g_ptrAccX, x, __ATOMIC_RELAXED);
    __atomic_store_n(&g_ptrAccY, y, __ATOMIC_RELAXED);
}
static void ptr_accum_take(int* dx, int* dy){
    static uint64_t lastUs = 0;
    const uint64_t now = d2vita_now_us();
    int32_t ax = __atomic_exchange_n(&g_ptrAccX, 0, __ATOMIC_RELAXED);
    int32_t ay = __atomic_exchange_n(&g_ptrAccY, 0, __ATOMIC_RELAXED);
    const int32_t cap = ptr_cap256();
    if (cap > 0) {
        const float dt = (lastUs && now > lastUs) ? (float)(now - lastUs) / 1000000.f : (1.f / 60.f);
        int32_t bud = (int32_t)(ptr_pps() * dt * 256.f);
        if (bud < 512) bud = 512;              // a 2 px floor: a fast pump still moves
        if (bud > cap) bud = cap;               // no dead ends: what a late tick did not use is lost
        if (ax >  bud) ax =  bud; if (ax < -bud) ax = -bud;
        if (ay >  bud) ay =  bud; if (ay < -bud) ay = -bud;
    }
    lastUs = now;
    g_ptrRemX += ax; g_ptrRemY += ay;
    *dx = g_ptrRemX / 256; *dy = g_ptrRemY / 256;
    g_ptrRemX -= *dx * 256; g_ptrRemY -= *dy * 256;
}
static void ptr_accum_discard(){
    __atomic_store_n(&g_ptrAccX, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_ptrAccY, 0, __ATOMIC_RELAXED);
    g_ptrRemX = 0; g_ptrRemY = 0;
}
static int pad_sampler_thread(SceSize, void*){
    SceCtrlData c;
    uint64_t prevUs = 0;
    for (;;) {
        // Blocks until the driver has a NEW sample (~60 Hz): no spinning, and
        // no sample is ever missed whatever the guest is doing.
        if (sceCtrlReadBufferPositive(0, &c, 1) >= 1) {
            const uint64_t nowUs = d2vita_now_us();
            float dt = (prevUs && nowUs > prevUs) ? (float)(nowUs - prevUs) / 1000000.f : (1.f / 60.f);
            prevUs = nowUs;
            pad_push(c);
            if (__atomic_load_n(&g_ptrAccOn, __ATOMIC_RELAXED)) {
                if (dt < 0.004f) dt = 0.004f;      // bounds a bad/duplicate stamp
                if (dt > 0.050f) dt = 0.050f;      // a long gap is not one huge step
                const float lx = (c.lx - 128) / 128.f, ly = (c.ly - 128) / 128.f;
                if (std::fabs(lx) > g_dz || std::fabs(ly) > g_dz) {
                    // g_sens px per 1/30 s is the historical speed: keep it in
                    // px/s, so the same stick push moves the pointer at the
                    // same speed whatever the tick rate is.
                    const float k = g_sens * 30.f * dt;
                    if (ptr_follow_on()) {
                        // 60 Hz, straight into the pointer (see ptr_follow_step).
                        // A tap keeps the pointer where it pressed (tap_grip).
                        if (!tap_grip())
                            ptr_follow_step(lx * std::fabs(lx) * k, ly * std::fabs(ly) * k);
                    } else {
                        const float k256 = k * 256.f;
                        ptr_accum_add((int32_t)(lx * std::fabs(lx) * k256),
                                      (int32_t)(ly * std::fabs(ly) * k256));
                    }
                } else {
                    // Stick back in the deadzone: no side is pushed any more.
                    __atomic_store_n(&g_edgeScroll, 0, __ATOMIC_RELAXED);
                }
            }
        }
        else sceKernelDelayThread(2000);
    }
    return 0;
}
static void pad_sampler_start(){
    SceUID th = sceKernelCreateThread("d2_pad", pad_sampler_thread, 0x10000100, 0x4000, 0, 0, nullptr);
    if (th >= 0) {
        if (sceKernelStartThread(th, 0, nullptr) == 0) { g_padThreadOn = 1; return; }
        sceKernelDeleteThread(th);                // created but never started
    }
}

// Keyboard repaint: once the guest stops presenting (EMPIRES presents nothing
// after it creates the name 'edit'), the panel only exists in the port's
// state. Every key move presses the same frame again with the overlay drawn on
// top. force=1 asks for a repaint now (a key moved); the call is still floored
// at 50 ms so a held d-pad cannot outrun the display.
// Set when the panel CLOSES: the frame on screen still shows it, and the tick
// must repaint once the guest is quiet. Cleared by the repaint that succeeds.
static volatile int g_kb_hide_pending = 0;
// The panel opened BY ITSELF because a text field took the focus (never by a
// button). ENTER closes it in that case -- see press() below.
static volatile int g_kb_auto = 0;
// Last name box whose panel the player CLOSED, and when. A guest that repaints
// its dialog calls SetFocus again immediately; without this the auto-open put
// the panel straight back and the close looked ignored ("keyboard stays on
// screen", 2026-12-10). Same box, 3 s: no auto-open. Manual R+Triangle still
// opens it.
static uint32_t g_kb_closed_box = 0;
static volatile uint64_t g_kb_closed_us = 0;
// Click inside the focused edit child (game pixels): open the keyboard again,
// even during the 3 s quiet after Select/Enter closed it (16:06 request).
// The child rect is the same game-pixel space as g_cx/g_cy.
static void kb_open_for_edit_hit(int gx, int gy){
    if (g_guest != 2 || g_kb.open) return;
    if (!wx86_child_focus || !wx86_child_rect) return;
    const uint32_t h = wx86_child_focus();
    int x = 0, y = 0, w = 0, ht = 0;
    if (!h || !wx86_child_rect(h, &x, &y, &w, &ht)) return;
    if (gx < x || gx >= x + w || gy < y || gy >= y + ht) return;
    g_kb_closed_box = 0;
    g_kb_last_focus = h;
    kb_open_now();
    d2vita_progress("clavier: ouverture par clic dans le champ");
}
// A forced repaint (the panel is closing) is REFUSED while the guest has a
// frame in flight: d2vita_repaint_last() returns 0 then and the closed panel
// stayed on screen until the next guest present. The 2026-12-13 20:06 log shows
// exactly that at 57 s (`clavier: peinture impossible (une image du jeu est en
// vol)`). The flag makes the input tick try again, so the panel leaves as soon
// as the pipe is free.
static volatile int g_repaint_want = 0;
// The name box retires itself, then asks for the frame that removes it.
static void kb_force_repaint(void) { g_repaint_want = 1; }
static int kb_repaint(int force){
    static uint64_t lastTry = 0;
    const uint64_t now = sceKernelGetProcessTimeWide();
    // force >= 2 = "the panel is CLOSING, show that NOW": no floor at all. Key
    // moves keep the 50 ms floor so a held d-pad cannot outrun the display.
    const uint64_t floorUs = force >= 2 ? 0ull : (force ? 50000ull : 250000ull);
    if (now - lastTry < floorUs) return 0;
    if (!force && now - g_last_flip_us < 250000ull) return 0;   // the guest is drawing
    lastTry = now;
    // First three rounds also nudge the guest to paint, so its own name box
    // can appear instead of only the port's keyboard.
    static int nudge = 0; if (nudge < 3) { ++nudge; d2vita_inject("paint",0,0); }
    if (!d2vita_repaint_last()) {
        // Silence here cost a whole run: the panel stayed on screen and the log
        // could not say whether the close was asked for. One line, then at most
        // one per 2 s.
        if (force >= 2) { g_repaint_want = 1;                // retried by the tick
            static uint64_t lastSay = 0; const uint64_t t = sceKernelGetProcessTimeWide();
            if (t - lastSay > 2000000ull) { lastSay = t;
                d2vita_progress("clavier: peinture impossible (une image du jeu est en vol)"); } }
        return 0; }
    g_repaint_want = 0;
    if (!g_kb.open) g_kb_hide_pending = 0;      // the closed panel is off the screen now
    if (force >= 2) { static int nclose = 0; if (nclose < 8) { ++nclose;
        d2vita_progress("clavier: panneau retire de l'ecran (peinture forcee)"); } }
    static bool said = false; if (!said) { said = true;
        d2vita_progress("clavier: ecran repeint par le port (le jeu ne presentait plus)"); }
    return 1;
}
// One bounded line per keyboard action. NEVER the character itself — this
// keyboard also serves passwords, so only the cell and the action kind are
// logged. It tells "the tick never saw the button" from "the key never
// reached the game".
static void kb_action_log(int r, int c, int act){
    static int n = 0;
    if (n >= 12) return;
    if (++n == 12) { d2vita_progress("clavier: journal des touches plafonne (12 lignes)"); return; }
    char m[96];
    snprintf(m, sizeof m, "clavier: touche r=%d c=%d action=%d", r, c, act);
    d2vita_progress(m);
}

// THE GAME'S SCROLL BORDER, in pixels (2026-12-15 17:58).
//
// EMPIRES scrolls the map by itself whenever the cursor sits in the window's
// border band (Ghidra FUN_004b2e00: band = [cfg+0x8c4] px, window rect from
// GetWindowRect, cursor from GetCursorPos). At 640x480 the command panel is at
// the bottom of the screen, so a stick pointer left over a panel button parks
// inside that band and the map keeps scrolling into black unexplored land
// while the player does nothing.
//
// This reads the band from the guest (DAT_00585e88 -> +0xc -> +0x8c4) EVERY
// tick and keeps the pointer a little inside it, moving or not. The value was
// cached once before and read as 3 px at 21 s, before the game loaded its
// options; the game can change it (Scroll Speed), so it is re-read. Any guest
// without that structure (D2) reads fail and the guard is off.
static int aoe_scroll_band(d2rt::Cpu* cpu) {
    static uint32_t bandAddr = 0, stateAddr = 0;  // guest addresses, 0 = unknown
    static int said = 0;
    if (!cpu) return 0;
    uint8_t b[4];
    if (!g_d2base) return 0;
    // AoE2 (2026-12-21, static from EMPIRES2.EXE). The keyboard-scroll routine
    // (VA 0x5c7e8c) reads: app = [0x6645c4]; state = [app+0x1d8] and only
    // scrolls when state is 4..7; the mouse edge band is [ [app+0x24] + 0x8c8 ].
    // The AoE1 layout below (0x585e88 -> +0x0c -> +0x8c4) never resolved on
    // EMPIRES2, so the band stayed 0 and g_aoeInGame stayed 0. Read the game's
    // real fields and publish them (one log line per change, 24 at most).
    {
        uint32_t app = 0;
        if (cpu->read(g_d2base + 0x2645c4u, b, 4)) std::memcpy(&app, b, 4);
        if (app) {
            auto R = [&](uint32_t a) -> long {
                uint32_t v = 0;
                if (!cpu->read(a, &v, 4)) return -1;
                return (long)v; };
            auto Rb = [&](uint32_t a) -> long {
                uint32_t v = 0;
                if (!cpu->read(a, &v, 1)) return -1;
                return (long)(v & 0xff); };
            const long st = R(app + 0x1d8u);
            // comm handler = [0x664520] (static) or [app+0x1b0]; hold state at
            // +0x1e38: 4 = held (paused), 5 = running (0x42d280 / 0x42d260).
            long comm = R(0x664520u);
            if (comm <= 0) comm = R(app + 0x1b0u);
            long held = (comm > 0) ? R((uint32_t)comm + 0x1e38u) : -1;
            const long cfg = R(app + 0x24u);
            const long band2 = (cfg > 0) ? R((uint32_t)cfg + 0x8c8u) : -1;
            // The view (class vtable 0x62c7cc, ctor 0x5c5330) hangs at
            // [GameScreen+0x1064]. Its update/scroll routine (0x5c7e60) only
            // scrolls when GetForegroundWindow() == [[view+0x20]+4] and
            // [view+0x78] != 0. DIAG: follow all of it.
            // GameScreen = [app+0x149c] (ctor 0x4d70c0, vtable 0x624914); its
            // view is at +0x1064 and the "Game Paused" label at +0x11a8.
            // [app+0x41c] is another object (vtable 0x62c9cc) - log both.
            const long gs = R(app + 0x149cu);
            const long scr = R(app + 0x41cu);
            const long view = (gs > 0) ? R((uint32_t)gs + 0x1064u) : -1;
            const long vvt = (view > 0) ? R((uint32_t)view) : -1;
            const long v78 = (view > 0) ? R((uint32_t)view + 0x78u) : -1;
            const long win = (view > 0) ? R((uint32_t)view + 0x20u) : -1;
            const long winhw = (win > 0) ? R((uint32_t)win + 4u) : -1;
            const long lab = (gs > 0) ? R((uint32_t)gs + 0x11a8u) : -1;
            const long f1 = R(app + 0x9a9u), f2 = R(app + 0x9aau);
            // Scroll hotkeys, group 2 = the 4 scroll directions (table
            // [app+0x10a4], getter 0x472e50: rows[group] + col*12, key dword
            // at +0, ctrl/alt/shift bytes at +8/+9/+10). DIAG: dump cols 0..7.
            long hk[8]; int hkm = 0;
            for (int i = 0; i < 8; ++i) hk[i] = -1;
            {
                long tbl = R(app + 0x10a4u);
                long rows = (tbl > 0) ? R((uint32_t)tbl + 0xcu) : -1;
                long cnts = (tbl > 0) ? R((uint32_t)tbl + 0x10u) : -1;
                long row2 = (rows > 0) ? R((uint32_t)rows + 8u) : -1;
                long cnt2 = (cnts > 0) ? R((uint32_t)cnts + 8u) : -1;
                for (int i = 0; i < 8 && row2 > 0 && i < cnt2; ++i) {
                    uint32_t rec = (uint32_t)row2 + (uint32_t)i * 12u;
                    long k = R(rec);
                    int c = (int)Rb((uint32_t)rec + 8u), a = (int)Rb((uint32_t)rec + 9u), s = (int)Rb((uint32_t)rec + 10u);
                    hk[i] = (k < 0) ? -1 : (k & 0xff);
                    if (c > 0 || a > 0 || s > 0) hkm |= (1 << i);
                }
            }
            const long forced = R(0x7715d8u);
            const long labvis = (lab > 0) ? R((uint32_t)lab + 0x6cu) : -1;
            // PAUSE (2026-12-21): single-player resume. PauseEnd 0x42d260 sets
            // the comm state to 5 ("resume pending") and posts WM_USER 0x17a3;
            // the world stays frozen until the comm turn loop puts it back to
            // 3, the state the game has during real play (probe at 130 s). In
            // single player ([comm+0x10e4]==0) that loop does not run here: the
            // log shows 4 -> 5 at 225 s and still 5 at 241 s, world and view
            // frozen. Put the running state back (only that word). Revert:
            // delete this block.
            const long solo = (comm > 0) ? R((uint32_t)comm + 0x10e4u) : -1;
            // 2026-12-22: do NOT write gs+0x17a4/gs+0x17a8 here. Disassembly
            // (GameScreen::runTurns, 0x4dba11-0x4dba94) shows they are
            // m_isGameOver (+0x17a4) and m_isReplayFinished (+0x17a8): writing 1
            // made the guest show "Finished replaying game." and "Game over."
            // right after a Save Game resumed (log 13:21, 167-172 s). Only the
            // resume state word goes back to 3.
            if (held == 5 && solo == 0 && gs > 0) {
                uint32_t v3 = 3u;
                cpu->write((uint32_t)comm + 0x1e38u, &v3, 4);
                held = 3;
                static int n5 = 0; if (n5 < 8) { ++n5; char m[112];
                    std::snprintf(m, sizeof m, "pause: etat 5 -> 3 (solo, apres reprise) #%d", n5);
                    d2vita_progress(m); } }
            // Scroll/camera DIAG (2026-12-21): the camera of the view is at
            // [view+0x10c]+0x168 (x) / +0x16c (y), written by 0x4aca30 from the
            // keyboard-scroll routine 0x5c7e60 (its timers: [view+0x8c4]/+0x8c8).
            // [app+0x84] is the MCI/music window object, [0x66ea48+0x10] the
            // active screen object (0x9f620) that receives the messages first.
            const long cam = (view > 0) ? R((uint32_t)view + 0x10cu) : -1;
            const long camx = (cam > 0) ? R((uint32_t)cam + 0x168u) : -1;
            const long camy = (cam > 0) ? R((uint32_t)cam + 0x16cu) : -1;
            const long v8c4 = (view > 0) ? R((uint32_t)view + 0x8c4u) : -1;
            const long v8c8 = (view > 0) ? R((uint32_t)view + 0x8c8u) : -1;
            const long v16c = (view > 0) ? R((uint32_t)view + 0x16cu) : -1;
            // DIAG (2026-12-21): view show gate and the mouse gate of 0x4a0cd0.
            const long v38 = (view > 0) ? R((uint32_t)view + 0x38u) : -1;
            const long v6c = (view > 0) ? R((uint32_t)view + 0x6cu) : -1;
            const long v70 = (view > 0) ? R((uint32_t)view + 0x70u) : -1;
            const long sact = R(0x66ea48u + 0xad4u);
            const long v84 = R(app + 0x84u);
            const long vact = R(0x66ea48u + 0x10u);
            static long lst[29] = {-2,-2,-2,-2,-2,-2,-2,-2,-2,-2,-2,-2,-2,-2,-2,-2,-2,-2,-2,-2,-2,-2,-2,-2,-2,-2,-2,-2,-2};
            static int nlog = 0;
            const long now[29] = {st, band2, held, f1, f2, scr, gs, view, vvt, v78, win, winhw, lab,
                                  hk[0], hk[1], hk[2], labvis, camx, camy, v8c4, v8c8, v16c, v84, vact,
                                  (long)hk[3], v38, v6c, v70, sact};
            bool chg = false;
            const long prevSt = lst[0];
            for (int i = 0; i < 29; ++i) if (now[i] != lst[i]) { chg = true; lst[i] = now[i]; }
            // A change of `etat` is always logged (up to 600 lines): the 120-line
            // budget was spent in a burst inside one game state, so the return
            // to the campaign screen after a mission (2026-12-22) left no state
            // line at all. Toggling fields inside one state keep the old cap.
            if ((chg && nlog < 120) || now[0] != prevSt) { if (now[0] != prevSt) nlog = nlog > 120 ? 120 : nlog;
                if (nlog < 600) { ++nlog; char m[540];
                std::snprintf(m, sizeof m,
                    "jeu: etat=%ld bande=%ld pause=%ld drapeaux=%ld/%ld scr41c=0x%lx gs=0x%lx vue=0x%lx vt=0x%lx v78=0x%lx win=0x%lx hwnd=0x%lx pause_label=0x%lx vis=%ld hk=%ld/%ld/%ld/%ld/%ld/%ld/%ld/%ld mods=%x forced=%ld cam=%ld,%ld v8c4=%ld v8c8=%ld v16c=%ld mci=0x%lx actif=0x%lx v38=%ld v6c=%ld v70=%ld sact=%ld",
                    st, band2, held, f1, f2, scr, gs, view, vvt, v78, win, winhw, lab, labvis,
                    hk[0], hk[1], hk[2], hk[3], hk[4], hk[5], hk[6], hk[7], hkm, forced,
                    camx, camy, v8c4, v8c8, v16c, v84, vact, v38, v6c, v70, sact);
                d2vita_progress(m); } }
            __atomic_store_n(&g_aoeInGame, (st >= 4 && st <= 7) ? 1 : 0, __ATOMIC_RELAXED);
            // Main menu starts: mark it in the log and retire the on-screen
            // log panel at that stage.
            { static long lastMenuSt = -1;
              if (st == 2 && lastMenuSt != 2) d2vita_osd_hide_on_menu();
              lastMenuSt = st; }
            if (band2 > 0 && band2 <= 200) return (int)band2;
            return 0;
        }
    }
    if (!bandAddr) {
        static int tries = 0;
        if ((tries++ % 60) != 0) return 0;
        uint32_t base = 0, cfg = 0;
        if (!cpu->read(g_d2base + 0x185e88u, b, 4)) return 0;   // DAT_00585e88 in EMPIRES2.EXE
        std::memcpy(&base, b, 4);
        if (!base || !cpu->read(base + 0x0cu, b, 4)) return 0;
        stateAddr = base + 0x1b0u;     // game state word, FUN_0051b1d0 reads it too
        std::memcpy(&cfg, b, 4);
        if (!cfg || !cpu->read(cfg + 0x8c4u, b, 4)) return 0;
        int band = 0; std::memcpy(&band, b, 4);
        if (band <= 0 || band > 200) return 0;  // not filled in yet
        bandAddr = cfg + 0x8c4u;
    }
    { int st = 0;
      if (stateAddr && cpu->read(stateAddr, b, 4)) std::memcpy(&st, b, 4);
      __atomic_store_n(&g_aoeInGame, (st >= 4 && st <= 7) ? 1 : 0, __ATOMIC_RELAXED); }
    if (!cpu->read(bandAddr, b, 4)) return 0;
    int band = 0; std::memcpy(&band, b, 4);
    if (band <= 0 || band > 200) return 0;
    if (!said) { said = 1;
        char m[96]; std::snprintf(m, sizeof m, "input: bande de defilement du jeu = %d px", band);
        d2vita_progress(m); }
    return band;
}

// Weak on purpose: the host tests link this unit without the DirectDraw shim.
extern "C" int ddraw_present_quiet(d2rt::Cpu* c) __attribute__((weak));
extern "C" int ddraw_present_boundary(d2rt::Cpu* c) __attribute__((weak));
extern "C" void ddraw_aoe_probe(d2rt::Cpu* c, uint32_t hwnd) __attribute__((weak));
extern uint32_t g_hwnd;   // tools/rt_boot.cpp: the game's window handle
// DIAGNOSTIC (2026-12-22): where the input tick's time goes. The natprof line
// shows PeekMessageA at 1.0-1.55 s per 10 s in game (30 % of the native time)
// and the tick is called from inside it, but not what the tick spends. Three
// cumulative sums, printed once per 10 s: total tick, the guest frame boundary
// (which presents), and the guest probe. Revert: delete this block, the TkScope
// in d2vita_input_tick, and the input(10s) line.
static uint64_t g_tkTotal = 0, g_tkPres = 0, g_tkProb = 0, g_tkWin0 = 0;
static uint32_t g_tkTicks = 0, g_tkPresents = 0;
struct TkScope {
    uint64_t t0;
    uint64_t& pres; uint64_t& prob;
    ~TkScope() {
        const uint64_t t1 = d2vita_now_us();
        g_tkTotal += t1 - t0; g_tkPres += pres; g_tkProb += prob; ++g_tkTicks;
        if (!g_tkWin0) g_tkWin0 = t0;
        if (t1 - g_tkWin0 >= 10000000ull) {
            char m[208];
            std::snprintf(m, sizeof m,
                "input(10s): ticks=%lu total=%lluus (moy %lluus) present=%lluus (%lu presents) sonde=%lluus reste=%lluus",
                (unsigned long)g_tkTicks, (unsigned long long)g_tkTotal,
                g_tkTicks ? (unsigned long long)(g_tkTotal / g_tkTicks) : 0ull,
                (unsigned long long)g_tkPres, (unsigned long)g_tkPresents,
                (unsigned long long)g_tkProb,
                (unsigned long long)(g_tkTotal - g_tkPres - g_tkProb));
            d2vita_progress(m);
            g_tkTotal = g_tkPres = g_tkProb = 0; g_tkTicks = 0; g_tkPresents = 0; g_tkWin0 = t1;
        }
    }
};
extern "C" void d2vita_input_tick(d2rt::Cpu* cpu){
    uint64_t tkPres = 0, tkProb = 0;
    TkScope tkScope{ d2vita_now_us(), tkPres, tkProb };
    (void)tkScope;
    // THE GUEST'S FRAME BOUNDARY (ddraw_emul.cpp). This tick runs while EMPIRES
    // waits in GetMessageA with an empty queue -- the moment its frame is
    // finished. Presenting here, instead of on the 6 ms/40 ms timer, is what
    // stops the port from handing the display a half-composed frame: the
    // scroll smear of the 2026-12-14 12:05 run (primary writes 90-430/s,
    // presents 41/s, decided by a timer that knows nothing about the frame).
    // The quiet-batch entry stays for a guest that never empties its queue.
    { const uint64_t t = d2vita_now_us();
      if (ddraw_present_boundary && cpu) { if (ddraw_present_boundary(cpu)) ++g_tkPresents; }
      else if (ddraw_present_quiet && cpu) (void)ddraw_present_quiet(cpu);
      tkPres += d2vita_now_us() - t; }
    // IN-GAME PROBE (ddraw_emul.cpp): the minimap gates, the view position and
    // the pixel content of the view and minimap surfaces. Five lines from 85 s.
    // Revert: delete this line and ddraw_aoe_probe.
    { const uint64_t t = d2vita_now_us();
      if (ddraw_aoe_probe && cpu) ddraw_aoe_probe(cpu, g_hwnd);
      tkProb += d2vita_now_us() - t; }
    // A CLOSED PANEL MUST LEAVE THE SCREEN HERE, before anything can return.
    // This retry used to sit at the END of the tick, and the 2026-12-13 21:0x
    // log proves it was never reached: `clavier: peinture impossible` at 94 s
    // and then NOT ONE `panneau retire de l'ecran (peinture forcee)` in the
    // whole 199 s run, with the panel on screen for the rest of it. force 2 has
    // no floor, so the first free pipe takes it, and the success line is the
    // proof in the next log. Revert: delete this block.
    if (g_repaint_want || g_kb_hide_pending) kb_repaint(2);
    if (!g_ctl_init){
        g_ctl_init=true;
        sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
        sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
        pad_last_center();
        pad_sampler_start();
        d2vita_progress(g_padThreadOn ? "input: manette lue a 60 Hz (fil separe de la pompe)"
                                      : "input: fil manette ABSENT -> lecture dans la pompe");
        ch_gather(g_ch_def);   // the panel's "default" column: before the file overrides anything
        load_controls_txt();
        // The button table cannot be chosen here: at this point no guest
        // frame has been seen yet. guest_profile_tick() decides it from the
        // guest itself (pad state seen = D2), about 3 s into the run.
        d2vita_progress("input: profil du jeu (D2 ou jeu Win32) en attente de l'etat manette");
        d2vita_progress(g_stick_mode == 1 ? "input: stick gauche = defilement (fleches)"
                      : g_stick_mode == 2 ? "input: stick gauche desactive (stick=off)"
                                          : "input: stick gauche = pointeur");
        g_padcfg.deadzone = g_dz; g_padcfg.sens = g_sens;
        d2vita_progress(g_aim_bound ? "input: aim assist actif (sticks en mode vise)" : "input: clic simple (aucune action aim liee)");
        g_cx=g_game_w*0.5f; g_cy=g_game_h*0.5f;
        // Tick rate — D2_INPUTHZ, default 30.
        // Why it's capped: this tick makes TWO syscalls (sceCtrlPeek +
        // sceTouchPeek) and used to run at ~45-60 Hz (once per frame plus the
        // message pump, 16 ms gate) for a game that renders 12 frames per
        // second. It runs on USER_0, the core ALL guest threads are pinned
        // to — squarely on the critical path.
        // FLOOR AT 20 Hz, NOT NEGOTIABLE. This tick is the ONLY controller
        // sampling on a screen D2 has stopped redrawing — it's what makes the
        // pause menu's buttons actionable (see the PeekMessageA shim in
        // rt_boot.cpp for the full reason). Below 20 Hz, button edges get
        // missed and the original problem this fixed comes back.
        { const char* e=getenv("D2_INPUTHZ"); g_in_hz = e?atoi(e):30;
          if (g_in_hz < 20)  g_in_hz = 20;
          if (g_in_hz > 240) g_in_hz = 240;
          g_tap_ticks = g_in_hz*15/60; if (g_tap_ticks < 2) g_tap_ticks = 2;
          char m[80]; snprintf(m,sizeof m,"input: cadence %d Hz (tap<%d ticks)",
                               g_in_hz,g_tap_ticks); d2vita_progress(m); }
        d2vita_progress("input: controles physiques actifs");
    }
    // The rate limiter comes BEFORE any syscall: it's the syscall cost itself
    // that needs to be cut, not just the processing that follows it.
    { static uint64_t lastUs=0; const uint64_t now=d2vita_now_us();
      const uint64_t period = 1000000ull/(uint64_t)(g_in_hz>0?g_in_hz:30);
      if (lastUs && now-lastUs < period) return;
      lastUs = now; }
    ++g_itick;
    // The AoE probe is diagnostic only (see ddraw_aoe_probe): run it at the
    // TICK rate, not on every 16 ms gate call (it used to sit above, before
    // the limiter). Same for its screen-cursor probe.
    { const uint64_t t = d2vita_now_us();
      if (ddraw_aoe_probe && cpu) ddraw_aoe_probe(cpu, g_hwnd);
      tkProb += d2vita_now_us() - t; }
    // TICK RATE, every 5 s. The tick only runs when the guest pumps messages,
    // and in EMPIRES' menu it runs a few times per second at best. Without this
    // line "a press does nothing" cannot be told from "the tick never ran".
    { static uint32_t t5 = 0; static int n5 = 0;
      const uint32_t nowMs = (uint32_t)(d2vita_now_us() / 1000ull);
      if (!t5) { t5 = nowMs; n5 = g_itick; }
      else if (nowMs - t5 >= 5000u) { char m[112];
          snprintf(m, sizeof m, "input: %d ticks en %u ms (fil manette %s)",
                   g_itick - n5, (unsigned)(nowMs - t5), g_padThreadOn ? "actif" : "absent");
          d2vita_progress(m); t5 = nowMs; n5 = g_itick; } }
    // Buttons: every sample since the last tick, replayed one transition per
    // tick (pad_sampler.h). Sticks: the newest sample, as before.
    // The samples come from the 60 Hz pad thread when it runs. sceCtrlPeek in
    // the tick read the pad only when the GUEST pumped (4 times a second in
    // EMPIRES' menu) and the driver keeps about one second of history, so every
    // press made between two ticks was already gone (2026-12-09 log:
    // `input: pad` lines 8-9 s apart).
    SceCtrlData cd = g_padLast;                       // newest state, kept when nothing new
    const uint32_t fr = tick_frame();
    uint32_t vb = 0; uint8_t va[4]; d2vita_vpad_get(&vb, va);
    if (g_padThreadOn) {
        static padsmp::Sample smp[64];
        static uint32_t read = 0;
        const uint32_t head = g_padHead;              // samples written so far
        uint32_t first = read ? read : (head ? head - 1u : 0u);   // first tick: newest only
        if (head - first > 64u) first = head - 64u;
        int n = 0;
        for (uint32_t i = first; i < head && n < 64; ++i) {
            const PadSample& s = g_padRing[i % PAD_RING];
            cd.lx = s.lx; cd.ly = s.ly; cd.rx = s.rx; cd.ry = s.ry;
            g_padRaw = s.bits | vb;
            smp[n++] = padsmp::Sample{ s.ts, s.bits | vb };
        }
        read = head;
        cd.buttons = n > 0 ? g_btnLatch.tick(smp, n, fr) : g_btnLatch.state();
    } else {
      const int n = sceCtrlPeekBufferPositive(0, g_cbuf, 64);
      if (n < 1) return;
      static padsmp::Sample smp[64];
      for (int i = 0; i < n; ++i) smp[i] = padsmp::Sample{ g_cbuf[i].timeStamp, g_cbuf[i].buttons | vb };
      int newest = 0;
      for (int i = 1; i < n; ++i) if (g_cbuf[i].timeStamp > g_cbuf[newest].timeStamp) newest = i;
      const int no = padsmp::order(smp, n);
      if (no == 0) {                                   // no usable history (emulator): one current sample
          if (sceCtrlPeekBufferPositive(0, &cd, 1) < 1) return;
          g_padRaw = cd.buttons | vb;
          cd.buttons = g_btnLatch.tick_current(cd.buttons | vb, fr);
      } else {
          cd = g_cbuf[newest];
          g_padRaw = cd.buttons | vb;
          cd.buttons = g_btnLatch.tick(smp, no, fr);
      }
    }
    g_padLast = cd;
    if (va[0] != 128 || va[1] != 128) { cd.lx = va[0]; cd.ly = va[1]; }
    if (va[2] != 128 || va[3] != 128) { cd.rx = va[2]; cd.ry = va[3]; }
    touch_read(fr);
    // Raw pad sample, every ~2 s and 60 lines maximum. The 2026-12-09 run has
    // `input: autopilote coupe` (a button) but not one `input: stick` line, so
    // "the stick never moves the pointer" cannot yet be told apart from "the
    // stick is never read". This line settles it: lx/ly are the sample BEFORE
    // the deadzone, 128 = centred.
    { static unsigned long long pn = 0, np = 0;
      const unsigned long long now = d2vita_now_us();
      if (!pn || now - pn >= 2000000ull) { pn = now;
          if (np++ < 60) { char m[128];
              snprintf(m, sizeof m, "input: pad lx=%d ly=%d rx=%d ry=%d b=%08x",
                       (int)cd.lx, (int)cd.ly, (int)cd.rx, (int)cd.ry, (unsigned)cd.buttons);
              d2vita_progress(m); } } }
    const uint32_t b=cd.buttons, was=g_ctl_prev; g_ctl_prev=b;
    static int ilog=-1; if(ilog<0) ilog=getenv("D2_INPUTLOG")?1:0;
    // Autopilot (baked D2SCRIPT): cuts out on the FIRST physical action — the
    // script drives all the way into the game if nothing is touched
    // (headless tests), and steps aside as soon as the player takes over.
    static bool script_cut=false;
    if (!script_cut){
        float alx=(cd.lx-128)/128.f, aly=(cd.ly-128)/128.f;
        const bool touching=g_touch.down;
        if (b || touching || alx*alx+aly*aly > g_dz*g_dz){
            script_cut=true; d2vita_inject("scriptoff",0,0);
            d2vita_progress("input: autopilote coupe (prise en main)"); }
    }
    if (ilog && b!=was){ char m[96];
        snprintf(m,sizeof m,"input: buttons=%08x lx=%d ly=%d rx=%d ry=%d",(unsigned)b,cd.lx,cd.ly,cd.rx,cd.ry);
        d2vita_progress(m); }
    // Which guest we drive decides the whole button table: settle it BEFORE
    // the first press of this tick is resolved. Also settles the sticks' own
    // test (g_padst_seen) once, here, instead of 300 lines further down.
    guest_profile_tick();
    // Select -> on-screen log panel, for a guest that is NOT D2. RAW pad edge:
    // the latched Select block further down holds a transition for up to
    // kWaitTicks while the FRAME counter does not advance, and EMPIRES presents
    // about nine frames in 100 s -- the 2026-12-10 log shows one press toggled
    // the panel (76 s) and the next one was still queued when the run ended.
    // This edge depends on the pad only, as the requirement asks. bl_toggle's
    // own 200 ms debounce keeps it from firing twice for the same press.
    { static uint32_t selPrev = 0;
      const uint32_t raw = g_padRaw;
      if (g_guest == 2 && (raw & B_SELECT) && !(selPrev & B_SELECT)) bl_toggle();
      selPrev = raw; }
    // The music started: d2vita_osd_autohide_music (audio thread) set the flag
    // and hid the panel. The line is written HERE because log I/O must never
    // delay an audio grain.
    if (__atomic_exchange_n(&g_osd_music_hid, 0, __ATOMIC_RELAXED))
        d2vita_progress("osd: journal masque automatiquement (musique demarree) — Select pour l'afficher");
    // ---- FREEZE MARKER: L + UP ARROW ---------------------------------------
    // The player flags a slowdown; a timestamped line is logged, and analysis
    // looks at the 15 s BEFORE it.
    //
    // Why not the up arrow alone: it's already bound to potion 1 (see the
    // table above). An earlier version marked without intercepting, so the
    // potion would still fire — but every potion drink then logged a FALSE
    // marker too, whether or not anything was actually wrong. A marker that
    // fires on its own is no better than no marker.
    // Intercepted outright, so no lost potion and no spurious marker.
    if ((b&B_UP) && !(was&B_UP) && (b&B_L) && lagmark_on()) {
        static uint64_t lastMark = 0; static unsigned nMark = 0;
        const uint64_t now = d2vita_now_us();
        if (!lastMark || now - lastMark > 1000000ull) {
            lastMark = now; ++nMark;
            char m[128];
            snprintf(m, sizeof m,
                     ">>> MARQUE #%u — ralentissement signale par le joueur "
                     "(il vient de se produire, regarder les secondes PRECEDENTES)",
                     nMark);
            d2vita_progress(m);
        }
        return;                     // consomme : ni potion, ni autre effet
    }
    const bool layer=(b&B_R)!=0;
    // l+ combos only engage when R isn't ALSO held — R keeps first refusal
    // on every button below, same as it already had over L's own click.
    const bool l_layer=!layer && (b&B_L)!=0;
    bool moved=false;

    // L + Start = on-demand screenshot (ux0:data/AOE2/shot_<frame>.bmp) —
    // for capturing a rendering defect the test bench can't reproduce on its own.
    // L+Start: screenshot. The request covers BOTH presenters now (this CPU
    // path and Glide/GXM); the repaint makes sure a guest that stopped drawing
    // (AoE's name screen) still gets the request served at once.
    if ((b&B_START)&&!(was&B_START)&&(b&B_L)){ d2vita_shot_request(); (void)d2vita_repaint_last(); return; }
    // Ouverture automatique quand un champ texte prend le focus (sonde
    // text_focus_probe.cpp). La fermeture reste manuelle, d'ou le verrou : le
    // dernier focus vu suit la sonde meme vers 0, une fermeture au Select ne
    // rouvre rien, un retour au meme champ (focus passe par 0) est un nouveau
    // front. Jamais sous l'autopilote : les bancs tapent le nom du perso par
    // D2SCRIPT sans manette, le clavier resterait dessine sur toute la partie.
    if (script_cut){
        // D2 publishes its focused edit box in its own memory (text_focus_probe);
        // a foreign guest such as EMPIRES creates a real 'edit' child window and
        // focuses it through SetFocus (win32_shims_user32_d2.cpp). Either one
        // opens this port's keyboard, so a name can be typed on the New Player
        // screen without a special button.
        const uint32_t f = (g_guest == 2 && wx86_child_focus) ? wx86_child_focus()
                                                             : d2vita_text_focus();
        // A close by ENTER/HIDE must not be undone by the SAME box asking for
        // the focus again a tick later: the guest repaints its dialog and
        // re-focuses its name 'edit'. 3 s of quiet for that box.
        const bool just_closed = f != 0 && f == g_kb_closed_box &&
                                 d2vita_now_us() - g_kb_closed_us < 3000000ull;
        const bool rise = f != 0 && f != g_kb_last_focus && !just_closed;
        g_kb_last_focus = f;
        if (rise && !g_kb.open){ kb_open_now(); d2vita_progress("clavier: ouverture automatique"); g_kb_auto = 1;
            // Ask the guest for a paint: EMPIRES creates the name 'edit' and
            // draws the box around it from its own wndproc, and it presented
            // nothing after creating it (14:05 run: edit at 87 s, last frame
            // 85 s, next 40 s of timers only).
            d2vita_inject("paint",0,0); return; }
    }
    // R+Triangle OPENS the virtual keyboard (the radial menu's own
    // "keyboard" sector maps to "character"/C instead). Triangle ALONE stays
    // W (weapon swap, generic table below). Only handles the OPEN edge: once
    // open, Triangle (without R) reverts to its keyboard-internal role
    // (toggle echo masking, see the g_kb.open block below) — closing stays on
    // Select.
    const bool kb_open_edge = (b&B_TRI)&&!(was&B_TRI)&&layer;
    if (kb_open_edge && !g_kb.open){
        g_aim_refs=0; pad_leave();
        kb_open_now();
        return;
    }
    if (g_kb.open){
        g_aim_refs=0; pad_leave();                              // release the assist's click, if any
        g_lmb_stick=false; g_lmb_btn=false; lmb_update();       // release any held click
        auto edge=[&](uint32_t bit){ return (b&bit)&&!(was&bit); };
        // NEVER LOG THE TYPED CHARACTER, HERE OR ANYWHERE ELSE: this keyboard
        // is used to enter a Battle.net password. The only place the text
        // exists is g_kb's local echo, cleared on close.
        auto emit=[&](d2kb::Act a, char ch){
            switch(a){
                case d2kb::ACT_CHAR:  d2vita_inject("chr",(int)(unsigned char)ch,0); break;
                case d2kb::ACT_SPACE: d2vita_inject("chr",32,0); break;
                case d2kb::ACT_BACK:  d2vita_inject("key",0x08,0); break;
                case d2kb::ACT_ENTER: d2vita_inject("key",0x0D,0); break;
                default: break;                                  // MAJ/MASQUE/FERMER : etat local
            } };
        bool chg = false;                                       // a key moved: repaint now
        // ENTER confirms the name and HIDE closes, as their labels say. Both
        // ask for a repaint AFTER the close, so the panel does not stay painted
        // on the last frame. ENTER only closes for a non-D2 guest (EMPIRES' name
        // box): D2's login keeps the panel open after Enter, as before.
        auto press=[&](int r,int c){ char ch=0; const d2kb::Act a=d2kb::activate(g_kb,r,c,&ch);
            if (a != d2kb::ACT_NONE) { chg = true; kb_action_log(r, c, (int)a); }
            emit(a, ch);
            // WHICH guest this is must not decide whether the panel can be
            // closed. The 2026-12-10 20:xx log shows the cost of that: ENTER on
            // the panel (action=4) relayed VK_RETURN to the guest, the guest
            // read the 4 characters back, and the panel stayed on screen for
            // the rest of the run because `g_guest` was not 2 and no other rule
            // closed it. The panel now closes on ENTER when it was opened by
            // itself (a text field took the focus), when a name box holds text,
            // or for the non-D2 guest -- i.e. for every case this port drives.
            const bool name_box = wx86_child_box && wx86_child_box(0, nullptr,nullptr,nullptr,nullptr,nullptr);
            if (a == d2kb::ACT_CLOSE || (a == d2kb::ACT_ENTER && (g_guest == 2 || g_kb_auto || name_box))) {
                g_kb_hide_pending = 1;
                g_kb_closed_box = (g_guest == 2 && wx86_child_focus) ? wx86_child_focus() : d2vita_text_focus();
                g_kb_closed_us  = d2vita_now_us();
                d2vita_progress("clavier: fermeture demandee (touche ENTER/HIDE)"); } };
        if (edge(B_UP))    { d2kb::nav(g_kb,-1,0); chg = true; }
        if (edge(B_DOWN))  { d2kb::nav(g_kb, 1,0); chg = true; }
        if (edge(B_LEFT))  { d2kb::nav(g_kb, 0,-1); chg = true; }
        if (edge(B_RIGHT)) { d2kb::nav(g_kb, 0, 1); chg = true; }
        // Left stick: one cell as soon as it leaves the dead zone, then a
        // repeat while it stays pushed. The d-pad alone was reported awkward
        // ("cannot select keys with the stick or the d-pad", 2026-12-10).
        if (kb_stick_on()) {
            static int stepDir = 0; static uint64_t stepAt = 0;
            const float slx=(cd.lx-128)/128.f, sly=(cd.ly-128)/128.f;
            const float kthr = g_dz + 0.10f;                    // a clear push only
            int d = 0;
            if (std::fabs(slx) >= std::fabs(sly)) { if (slx >  kthr) d=2; else if (slx < -kthr) d=4; }
            // sceCtrlData.ly grows DOWNWARD (0 = pushed up), so a positive
            // value is "stick down" and must move the selection DOWN. Read the
            // other way it did the opposite (2026-12-10 report).
            else                                  { if (sly >  kthr) d=3; else if (sly < -kthr) d=1; }
            const uint64_t nowUs = d2vita_now_us();
            bool step = false;
            if (!d) stepDir = 0;
            else if (d != stepDir) { stepDir = d; step = true; stepAt = nowUs + 300000ull; }
            else if (nowUs >= stepAt) { step = true; stepAt = nowUs + 150000ull; }
            if (step) {
                if      (d==1) d2kb::nav(g_kb,-1,0);
                else if (d==2) d2kb::nav(g_kb, 0, 1);
                else if (d==3) d2kb::nav(g_kb, 1, 0);
                else           d2kb::nav(g_kb, 0,-1);
                chg = true;
            }
        }
        if (edge(B_SQR))  { d2kb::shift_cycle(g_kb); chg = true; }           // Square = shift (3 states)
        if (edge(B_TRI))  { d2kb::mask_toggle(g_kb); }           // Tri    = toggle echo mask
        if (edge(B_CIR))  { d2kb::echo_pop(g_kb); d2vita_inject("key",0x08,0); }   // Circle = backspace
        if (edge(B_START)){ d2kb::echo_clear(g_kb); d2vita_inject("key",0x0D,0); } // Start = Enter
        if (edge(B_SELECT)){ g_kb_hide_pending = 1; }            // Select = close (erased below)
        if (edge(B_CROSS)) press(g_kb.r, g_kb.c);
        {                                                        // tap sur une touche
            if (g_touch.down){ if(g_t_at<0){ g_t_at=g_itick; g_t_moved=false; }
                // Le clavier vit en pixels ÉCRAN (pas dans la fenêtre de jeu) :
                // pas de bandes à retirer ici, seulement l'échelle du pavé.
                g_t_x=g_touch.x*SCR_W/1920; g_t_y=g_touch.y*SCR_H/1088; }
            else if (g_t_at>=0){
                int r=0,c=0;
                if (g_itick-g_t_at<g_tap_ticks &&
                    d2kb::hit(d2kb::layout(g_kb), SCR_W, SCR_H, g_t_x, g_t_y, &r, &c)){
                    g_kb.r=r; g_kb.c=c; press(r,c); }
                g_t_at=-1; }
        }
        // ENTER/HIDE close: repaint at once, no floor -- the panel is 30% of the
        // screen and every tick it stays after the press is a press that looks
        // ignored. Retried by the next ticks while the repaint cannot go out
        // (a guest frame in flight), which is why the flag is only cleared by a
        // repaint that really happened.
        if (g_kb_hide_pending){ d2kb::close_kb(g_kb); kb_repaint(2); return; }
        kb_repaint(chg ? 1 : 0);                                 // the panel lives in the port now
        return;
    }

    // Select opens the radial menu IMMEDIATELY (no "tap = I" fallback: the
    // radial menu's 7 functions fully replace the old individual controls),
    // UNLESS controls.txt's top-level `select=` set a direct action instead
    // (voice_of.reason, Discord 28/09: wanted Select to reach the mercenary's
    // inventory rather than the radial menu). R+Select = Space, unchanged
    // either way — it never goes through g_select_act.
    {
        const bool selDown=(b&B_SELECT)!=0, selWas=(was&B_SELECT)!=0;
        if (selDown && !selWas) {
            if (layer) { g_sel_mode=SEL_SPACE; d2vita_inject("keydown",0x20,0); }
            else if (g_select_act.kind!=A_NONE) { g_sel_mode=SEL_CUSTOM; g_sel_engaged=g_select_act; do_press(g_sel_engaged); }
            // Le menu n'existe QUE sur le GPU. S'il n'est pas armé (.gxp
            // absent, atlas non alloué), ne pas l'ouvrir : un menu invisible
            // qui avale quand même les entrées serait pire que pas de menu.
            else if (d2gxm_ui_active()) { g_sel_mode=SEL_RADIAL; g_aim_refs=0; pad_leave(); radial_menu::begin(g_rm); }
            // No radial menu armed (a guest that does not use the D2 UI, e.g.
            // EMPIRES): Select hides/shows the on-screen log panel. Edge
            // only (selDown && !selWas), one action per press.
            else bl_toggle();
        }
        if (g_sel_mode==SEL_RADIAL) {
            g_lmb_stick=false; g_lmb_btn=false; lmb_update();      // release any click in progress
            float slx=(cd.lx-128)/128.f, sly=(cd.ly-128)/128.f;
            radial_menu::tick(g_rm, slx, sly);
        }
        if (!selDown && selWas) {
            if      (g_sel_mode==SEL_SPACE)  d2vita_inject("keyup",0x20,0);
            else if (g_sel_mode==SEL_CUSTOM) { do_release(g_sel_engaged); g_sel_engaged={A_NONE,0}; }
            else if (g_sel_mode==SEL_RADIAL) {
                const int idx = radial_menu::resolved_index(g_rm);
                radial_menu::end(g_rm);
                if (idx>=0) d2vita_inject("key", g_rm_slots[idx].vk, 0);
            }
            g_sel_mode=SEL_IDLE;
        }
        if (g_sel_mode==SEL_RADIAL) return;   // menu open: nothing else passes through to the game
    }
    // ---- Controls-help overlay (title screen only) -------------------------
    // Gated by d2_title_screen_active(cpu), recomputed at ~1/4 tick rate:
    // this signal doesn't need every-frame freshness, and cpu->read() is a
    // guest-memory read not worth paying every tick on the core all guest
    // threads share.
    bool title = d2ch_title_active_cached;
    { static int s_gate = 0;
      // D2 guest ONLY: d2_title_screen_active reads a Diablo II offset and
      // returned true on EMPIRES2's main menu too (g_114 is const true), so
      // the "Settings" tab was drawn in the bottom-left corner of the Age of
      // Empires II menu. g_padst_seen is the port's D2 discriminator (only
      // D2's frame hook publishes a pad state). Revert: drop `&& g_padst_seen`.
      if ((++s_gate & 3) == 0) d2ch_title_active_cached = d2_title_screen_active(cpu) && g_padst_seen; }

    // d2ch-local touch bookkeeping, in SCREEN space (SCR_W x SCR_H, per
    // controls_help.h's BAND_* constants) -- kept fully separate from the
    // D2-cursor's own g_t_*/GAME-space state further below, and reset
    // whenever the title screen isn't active or the panel's open/closed
    // mode changes, so nothing carries stale state across screens or across
    // that transition (letting stale state leak into the D2-cursor block's
    // own g_t_at bookkeeping, e.g., would make its NEXT genuine tap-click
    // silently stop registering).
    static int  ch_tap_at=-1, ch_tap_x0=0, ch_tap_y0=0;
    static bool ch_tap_moved=false, ch_tap_claimed=false;
    static bool ch_drag_have_prev=false;
    static int  ch_drag_prev_y=0;

    if (!title) {
        ch_tap_at = -1; ch_drag_have_prev = false; ch_tap_claimed = false;
        // Force-close: don't let a title-screen panel survive leaving the
        // title screen. No input leaks to D2 while `title` is false either
        // way (the whole consuming block lives inside the `else` below),
        // but without this, `g_ch.open` itself would survive a
        // title->false->true cycle and the panel would silently reappear
        // already open next time the title screen is reached (e.g. some
        // auto-advance/attract-mode path that leaves the title screen
        // without the player closing the panel via Circle/Start first).
        g_ch.open = 0;   // volatile int, not bool -- controls_help.h's State::open
    } else {
        // The tick's shared touch state (touch_read), in SCREEN space -- same
        // scaling as the keyboard's own touch handling below
        // (g_touch.x*SCR_W/1920), NOT pad_to_game()'s GAME-space output.
        bool ch_touched=false; int ch_tx=0, ch_ty=0;
        if (g_touch.down){
            ch_touched=true;
            ch_tx = g_touch.x*SCR_W/1920;
            ch_ty = g_touch.y*SCR_H/1088;
        }

        // A touch that closed the panel (or began on it) stays ours until the finger
        // lifts: otherwise the next tick would hand it to D2 as a click on the
        // title button that happens to sit under the Save button.
        static bool ch_latch=false, ch_prev_touch=false; static int ch_rep_key=-2;
        if (ch_latch) { if (!ch_touched) ch_latch=false; ch_prev_touch=ch_touched; return; }

        if (g_ch.open) {
            // Panel open: pad and touch drive the editor; nothing reaches D2.
            ch_tap_at = -1;
            const int hz = g_in_hz > 0 ? g_in_hz : 30;
            const int rep_delay = hz*2/5 > 1 ? hz*2/5 : 1, rep_period = hz/10 > 1 ? hz/10 : 1;
            static int ch_rep_n=0; static ced::Zone ch_zone={ced::Z_NONE,0,0,0};
            auto edge=[&](uint32_t bit){ return (b&bit)&&!(was&bit); };
            auto held_key=[&]()->int{
                if (b&B_UP) return ced::K_UP;      if (b&B_DOWN) return ced::K_DOWN;
                if (b&B_LEFT) return ced::K_LEFT;  if (b&B_RIGHT) return ced::K_RIGHT;
                if (b&B_CROSS) return ced::K_NEXT; if (b&B_SQR) return ced::K_PREV;
                return -1; };
            ced::Res res = ced::R_NONE;
            auto fold=[&](ced::Res r){ if (r > res) res = r; };
            if (ch_rep_key == -2) ch_rep_key = held_key();     // just opened: a key already held does not fire
            const int hk = held_key();
            if (hk != ch_rep_key) { ch_rep_key = hk; ch_rep_n = 0; if (hk >= 0) fold(ced::press(g_ch,(ced::Key)hk)); }
            else if (hk >= 0 && ++ch_rep_n >= rep_delay && (ch_rep_n-rep_delay) % rep_period == 0) fold(ced::press(g_ch,(ced::Key)hk));
            if (edge(B_TRI))   fold(ced::press(g_ch, ced::K_DEFAULT));
            if (edge(B_L))     fold(ced::press(g_ch, ced::K_TAB_L));
            if (edge(B_R))     fold(ced::press(g_ch, ced::K_TAB_R));
            if (edge(B_CIR) || edge(B_START)) fold(ced::R_CLOSE);
            if (ch_touched) {
                if (!ch_prev_touch) {
                    ch_zone = ced::hit(g_ch, ch_tx, ch_ty); ch_rep_n = 0;
                    fold(ced::touch(g_ch, ch_zone));
                } else if (ced::repeats(ch_zone) && ++ch_rep_n >= rep_delay && (ch_rep_n-rep_delay) % rep_period == 0) {
                    fold(ced::touch(g_ch, ch_zone));
                }
            } else ch_zone = ced::Zone{ced::Z_NONE,0,0,0};
            ch_prev_touch = ch_touched;
            if (res == ced::R_CHANGED) {
                ch_apply(g_ch.cur);
                if (ced::aim_bound(g_ch.cur) && !padst::on())
                    snprintf(g_ch.note, sizeof g_ch.note, "Aim assist is armed at launch: restart the game for it to take effect.");
                else if (ced::env_dirty(g_ch))
                    snprintf(g_ch.note, sizeof g_ch.note, "Game options take effect the next time the game starts.");
                else g_ch.note[0] = 0;
            }
            if (res == ced::R_CLOSE) { ch_save_and_close(); ch_latch = ch_touched; ch_rep_key = -2; }
            return;   // consumed: nothing this frame reaches D2's own input path
        }
        ch_prev_touch = ch_touched;

        // Panel closed: a touch gesture is "claimed" by d2ch (and from then
        // on never reaches D2) only if it BEGAN inside the icon band --
        // decided once, at the down edge, so a drag wandering in/out of the
        // band mid-gesture can't flip the verdict partway through, and so
        // every OTHER touch on this screen (D2's own title-screen buttons:
        // Single Player, Battle.net, Exit, ...) keeps reaching the ordinary
        // D2-cursor code below exactly as it did before this task.
        if (ch_touched) {
            if (ch_tap_at < 0) {
                ch_tap_at = g_itick; ch_tap_x0 = ch_tx; ch_tap_y0 = ch_ty; ch_tap_moved = false;
                ch_tap_claimed = d2ch::icon_hit(ch_tx, ch_ty);
            }
            if (std::abs(ch_tx-ch_tap_x0)>10 || std::abs(ch_ty-ch_tap_y0)>10) ch_tap_moved = true;
            if (ch_tap_claimed) return;   // consumed: this gesture is ours
            // not claimed: fall through, exactly like every tick before this task.
        } else if (ch_tap_at >= 0) {
            const bool tap_short = (g_itick-ch_tap_at < g_tap_ticks) && !ch_tap_moved;
            const bool claimed   = ch_tap_claimed;
            ch_tap_at = -1;
            if (claimed) {
                if (tap_short && d2ch::icon_hit(ch_tap_x0, ch_tap_y0)) { ch_open(); ch_rep_key = -2; }
                return;   // consumed: this release belonged to a claimed touch
            }
            // not claimed: fall through, D2's own release-tap-click logic
            // (the "Front touch" block further down) handles it as always.
        }
    }

    // Item assist owns the D-pad and Cross while it has labels to browse; with
    // none on the ground (or during its warm-up) they keep their normal
    // bindings, so a held Square never silently eats a potion.
    d2ia::Label ia_l[d2ia::MAX_LABELS]; int ia_n=0; d2ia::Hover ia_h{false,0,0};
    unsigned ia_dir=0; bool ia_confirm=false, ia_own=false;
    if (g_ia_refs>0 && g_ia.warm()){ ia_n=ia_read(cpu,ia_l,&ia_h); ia_own=ia_n>0; }
    // L, the aim button, is ALSO the pick-up button while the item assist has
    // labels to browse: holding Square and pressing L takes the focused item,
    // like Cross does. (Without labels L is the aim button as usual.)
    bool ia_l_confirm=false;
    if (ia_own && (b&B_L)&&!(was&B_L) && g_l_act.kind==A_AIM){ ia_l_confirm=true; ia_confirm=true; g_ia_l_owned=true; }
    // L: g_l_act, held (default: left click). R: g_r_act, held (default:
    // right click). Remappable via controls.txt's top-level `l=`/`r=`, but
    // ALWAYS independent of `layer`/`l_layer`: R keeps its own action while
    // still arming the r+ combo layer for the OTHER buttons (Triangle,
    // D-pad, Select), and likewise L for l+ — the two effects coexist
    // without conflict since `layer`/`l_layer` are re-read every tick, never
    // consumed by this block.
    if ((b&B_L)&&!(was&B_L)){ if (ia_l_confirm) g_l_engaged={A_NONE,0}; else { g_l_engaged=g_l_act; do_press(g_l_engaged); } }
    if (!(b&B_L)&&(was&B_L)){ do_release(g_l_engaged); g_l_engaged={A_NONE,0}; }
    if ((b&B_R)&&!(was&B_R)){ g_r_engaged=g_r_act; do_press(g_r_engaged); }
    if (!(b&B_R)&&(was&B_R)){ do_release(g_r_engaged); g_r_engaged={A_NONE,0}; }

    // Mapped buttons (edges, R/L layer sampled at the moment of press; R wins if both held)
    for (size_t i=0;i<sizeof g_btn/sizeof*g_btn;i++){
        bool now=(b&g_btn[i].bit)!=0, before=(was&g_btn[i].bit)!=0;
        if (now&&!before&&ia_own&&(g_btn[i].bit==B_CROSS||g_btn[i].bit==B_UP||g_btn[i].bit==B_LEFT||
                                   g_btn[i].bit==B_DOWN||g_btn[i].bit==B_RIGHT)){
            g_engaged[i]={A_NONE,0};
            if      (g_btn[i].bit==B_CROSS){ ia_confirm=true; g_ia_cross_owned=true; }
            else if (g_btn[i].bit==B_UP)    ia_dir|=d2ia::DIR_UP;
            else if (g_btn[i].bit==B_LEFT)  ia_dir|=d2ia::DIR_LEFT;
            else if (g_btn[i].bit==B_DOWN)  ia_dir|=d2ia::DIR_DOWN;
            else                            ia_dir|=d2ia::DIR_RIGHT;
            continue;
        }
        if (now&&!before){
            g_engaged[i]= layer?g_btn[i].layer:l_layer?g_btn[i].llayer:g_btn[i].base;
            // Foreign guest: say what this button sends, so a press that
            // reaches the pad but not the game can be told from one that
            // resolves to the wrong action.
            if (g_guest == 2) { char m[96];
                snprintf(m,sizeof m,"input: %s -> %s", bit_name(g_btn[i].bit), act_text(g_engaged[i]));
                d2vita_progress(m); }
            do_press(g_engaged[i]); }
        else if (!now&&before){ do_release(g_engaged[i]); g_engaged[i]={A_NONE,0}; }
    }

    // Sticks. With `aim` bound (and in game) the assist owns them: left =
    // walk only, right = free cursor, the aim button acts on the best target.
    // Otherwise the plain scheme: left = direct movement (orbit + held click),
    // right = free mouse with no click.
    bool aim_walking=false, aim_cur=false; pad::Target aim_tgt;
    if(!g_padst_seen){ padst::Snapshot probe; if(padst::read(probe)) g_padst_seen=true; }   // P9
    const bool d2_scheme = g_padst_seen;
    // The aim assist owns BOTH sticks when it is armed (left = walk, right =
    // free cursor), which is exactly what "the left stick does not move the
    // pointer" looked like on AoE: the boot log said `input: aim assist actif
    // (sticks en mode vise)` at 56 s and the stick lines that followed were the
    // assist's own cursor moves (73-74 s). It only makes sense for a guest that
    // publishes a pad state (the D2 engine); a foreign guest such as EMPIRES
    // must keep the free-pointer scheme. g_padst_seen is that test -- the same
    // one the stick block below already uses for d2_scheme.
    const bool aim_live = g_aim_bound && d2_scheme &&
                          aim_tick(cd, g_aim_refs>0, &aim_walking, &aim_cur, &aim_tgt);
    if (g_aim_bound && !d2_scheme) {
        static bool said = false;
        if (!said) { said = true;
            d2vita_progress("input: aim assist arme mais ignore (pas un jeu D2): stick gauche = pointeur"); }
    }
    // The arrow keys of stick=scroll belong to the free-pointer path only: any
    // other path must not leave one held down. In pointer mode the left-stick
    // edge scroll (g_edgeScroll, see ptr_follow_step) holds them the same way.
    if (!d2_scheme && !aim_live && g_stick_mode == 0) {
        const uint32_t want = (stick_edge_on() ? __atomic_load_n(&g_edgeScroll, __ATOMIC_RELAXED) : 0u);
        edge_keys_apply(want);
    } else if (!(!d2_scheme && !aim_live && g_stick_mode == 1)) scroll_release_all();
    static bool dm=false;
    // The pointer is stick-driven only on the free-pointer path: anywhere else
    // the sampler's travel is dropped at once, so it cannot reappear later.
    __atomic_store_n(&g_ptrAccOn, (!d2_scheme && !aim_live && g_stick_mode == 0) ? 1 : 0,
                     __ATOMIC_RELAXED);
    if (aim_live){
        dm=false; g_lmb_stick=false; ptr_accum_discard();
    } else if (!d2_scheme) {                      // P9: free pointer (AOE / any non-D2 guest)
        dm=false; g_lmb_stick=false;
        float lx=(cd.lx-128)/128.f, ly=(cd.ly-128)/128.f;
        if (g_stick_mode == 2) {                  // stick=off: no stick action at all
            /* nothing: buttons and touch still work */
            ptr_accum_discard();
        } else if (g_stick_mode == 1) {           // stick=scroll: press the arrow keys
            stick_scroll(lx, ly);
            ptr_accum_discard();
        } else {
            int adx = 0, ady = 0;
            if (ptr_follow_on()) {
                // The 60 Hz sampler already moved g_cx/g_cy (single writer):
                // here we only report it, so WM_MOUSEMOVE still goes out with
                // the current position at tick rate.
                if (g_ptrFollowMoved) { g_ptrFollowMoved = 0; moved=true; }
                ptr_accum_discard();
            } else {
            if (tap_grip()) ptr_accum_discard();     // a tap keeps the pointer where it pressed
            ptr_accum_take(&adx, &ady);
            if (adx || ady) {
                const float sc = g_game_w / 800.f;   // same width factor as before
                g_cx += (float)adx * sc; g_cy += (float)ady * sc; moved=true;
            }
            }
            // A2 (2026-12-09): prove the left stick reaches the emulated
            // cursor. One line per 250 ms while the stick travels.
            if (moved) { static uint64_t lastLogUs=0; const uint64_t nowUs=d2vita_now_us();
              if (!lastLogUs || nowUs-lastLogUs>=250000ull){ lastLogUs=nowUs;
                  char m[112];
                  snprintf(m,sizeof m,"input: stick -> %d,%d (lx=%d ly=%d)",
                           (int)g_cx,(int)g_cy,(int)cd.lx,(int)cd.ly);
                  d2vita_progress(m); } } }
    } else {
        float lx=(cd.lx-128)/128.f, ly=(cd.ly-128)/128.f;
        float lm=std::sqrt(lx*lx+ly*ly);
        if (!dm && lm>g_dz+0.05f) dm=true; else if (dm && lm<g_dz) dm=false;
        if (dm){
            float r=g_orbit*(g_game_h/600.f);
            g_cx = g_game_w*0.5f + lx*r;
            g_cy = g_game_h*(g_anchor_y_pm/1000.f) + ly*r;
            moved=true;
            g_lmb_stick=true;
        } else g_lmb_stick=false;

        // Right stick: free mouse, NO click (inactive during direct movement)
        if (!dm){
            float rx=(cd.rx-128)/128.f, ry=(cd.ry-128)/128.f;
            if (std::fabs(rx)>g_dz || std::fabs(ry)>g_dz){
                float sc=g_sens*(g_game_w/800.f);
                g_cx += rx*std::fabs(rx)*sc; g_cy += ry*std::fabs(ry)*sc; moved=true; }
        }
    }

    // Out of game there is no assist: the aim button is a plain left click, so
    // menus and character select need no separate L.
    { const bool menuClick = g_aim_bound && !aim_live && g_aim_refs>0;
      if (menuClick != g_aim_menu_lmb){ g_aim_menu_lmb = menuClick; lmb_update(); } }

    // The assist keeps the cursor while it holds an interaction; the touch
    // screen only moves it otherwise, and what the finger sets becomes the
    // spot the assist hands back to.
    { bool tmoved=false;
      touch_tick(aim_live ? !g_assist->cursorOwned() : true, &tmoved);
      if (tmoved){ moved=true; if (aim_live) g_assist->setCursor((int)g_cx,(int)g_cy); } }

    if (!(b&B_CROSS)) g_ia_cross_owned=false;
    if (!(b&B_L)) g_ia_l_owned=false;
    const bool walking = aim_live ? aim_walking : dm;
    if (g_ia_refs>0){
        if (walking){ g_ia.reset(0); g_ia_lmb=false; }       // walking with the stick: drop any pick-up
        else {
            d2ia::In in{ia_l, ia_n, ia_h, ia_dir, ia_confirm, ((b&B_CROSS)&&g_ia_cross_owned)||((b&B_L)&&g_ia_l_owned), moved||aim_cur,
                        (int)g_cx, (int)g_cy, g_game_w/2, g_game_h*g_anchor_y_pm/1000};
            const d2ia::Out o=g_ia.tick(in);
            if (o.move && !(aim_live && g_assist->interacting())){
                g_cx=(float)o.mx; g_cy=(float)o.my; moved=true;
                if (aim_live) g_assist->setCursor(o.mx,o.my);
            }
            g_ia_lmb=o.lmb;
        }
    }

    if (g_cx<0)g_cx=0; if (g_cx>g_game_w-1)g_cx=(float)(g_game_w-1);
    if (g_cy<0)g_cy=0; if (g_cy>g_game_h-1)g_cy=(float)(g_game_h-1);
    // Keep the pointer OUT of the game's scroll border (see aoe_scroll_band
    // above): FUN_004b2e00 scrolls whenever GetCursorPos sits inside the band.
    // The guard used to act only while the stick rested, so a pointer pushed
    // down to the command panel still sat in the band and the map scrolled
    // into black land. Now it acts on EVERY tick: the pointer stops 2 px inside
    // the band on all four sides and never reaches it. The d-pad still scrolls
    // the map: it sends the arrow keys, which the guest handles itself.
    { const int band = aoe_scroll_band(cpu);
      __atomic_store_n(&g_scrollBandGuard, band > 0 ? band : 0, __ATOMIC_RELAXED);
      if (band > 0) {
          float nx = g_cx, ny = g_cy;
          scroll_guard_xy(&nx, &ny);
          if ((int)nx != (int)g_cx || (int)ny != (int)g_cy) {
              static int ncl = 0;
              if (ncl < 6) { ++ncl; char m[128];
                  std::snprintf(m, sizeof m,
                                "input: pointeur retenu hors bande %d,%d -> %d,%d (bande %d px)",
                                (int)g_cx, (int)g_cy, (int)nx, (int)ny, band);
                  d2vita_progress(m); }
              g_cx = nx; g_cy = ny; moved = true;
              // Publish the guarded position NOW: the guest reads its pointer
              // with GetCursorPos on its own frames, not only at this tick.
              wx86_set_cursor((uint32_t)g_cx, (uint32_t)g_cy);
          }
          // 2026-12-16 14:28 log: when the match screen appeared the game
          // called SetCursorPos(0,0) (game cursor blit 59 s: dst=(0,0)
          // curseur=0,0) while the port pointer was at 557,474. A cursor at
          // (0,0) sits inside the game's scroll border, so FUN_004b2e00 panned
          // the view into the black corner before the player touched the
          // stick. The port owns the pointer: put the guest cursor back on
          // g_cx/g_cy every tick when the game moved it away. Revert: delete
          // this block.
          uint32_t gx=0, gy=0; wx86_get_cursor(&gx, &gy);
          if ((int)gx != (int)g_cx || (int)gy != (int)g_cy) {
              static int nback=0;
              if (nback < 6) { ++nback; char m[128];
                  std::snprintf(m,sizeof m,"input: curseur du jeu %u,%u remis au pointeur %d,%d",
                                gx, gy, (int)g_cx, (int)g_cy);
                  d2vita_progress(m); }
              wx86_set_cursor((uint32_t)g_cx, (uint32_t)g_cy);
          }
      }
    }
    if (moved) {
        d2vita_inject("move",(int)g_cx,(int)g_cy);
        // Foreign guest: keep OUR arrow on the stick position even while the
        // game does not repaint (d2vita_pointer_at draws into the presented
        // buffer). A D2 guest paints its own pointer, so it is left alone.
        if (!d2_scheme) { int sx = 0, sy = 0;
            game_to_screen((int)g_cx, (int)g_cy, &sx, &sy); d2vita_pointer_at(sx, sy); }
    }
    lmb_update();

    // Overlay: a diamond on the aim target, cyan corner brackets on the ground
    // item the item assist has focused (the rect the game itself laid out).
    {
        OverlayPub ov{};
        if (aim_live && aim_tgt.has && g_diamond){
            ov.retHas=1; ov.retVer=aim_tgt.verified?1:0; ov.retX=aim_tgt.sx; ov.retY=aim_tgt.sy;
        }
        if (g_ia_refs>0 && !walking){
            const uint32_t f=g_ia.focus();
            if (f) for (int i=0;i<ia_n;i++) if (ia_l[i].id==f){
                ov.lootHas=1; ov.lootX=(ia_l[i].x1+ia_l[i].x2)/2; ov.lootY=(ia_l[i].y1+ia_l[i].y2)/2;
                ov.lootW=ia_l[i].x2-ia_l[i].x1; ov.lootH=ia_l[i].y2-ia_l[i].y1;
                break; }
        }
        overlay_set(ov);
    }

    // Keyboard keepalive, for the paths that fall through with the panel open
    // (the keyboard block above repaints on its own), and for the ONE repaint
    // that removes the panel from the screen after it closes.
    if (g_kb.open) kb_repaint(0);
    else if (g_kb_hide_pending) kb_repaint(1);
    else if (g_repaint_want) kb_repaint(2);            // a refused close repaint
}


// Wall-clock UNIX time via SceRtc: newlib's time() returns 0 under Vita3K
// (epoch 1970), which fed D2's save/date paths a degenerate value. SceRtc
// ticks are microseconds since 0001-01-01 UTC.
extern "C" long long d2vita_wall_unix(void) {
    SceRtcTick t;
    if (sceRtcGetCurrentTick(&t) < 0) return 0;
    long long unixsec = (long long)(t.tick / 1000000ull) - 62135596800ll;
    return unixsec > 0 ? unixsec : 0;
}

// System language -> Windows LCID, so SID_AUTH_INFO reports the console's REAL
// language (a French Vita -> French, an English Vita -> English). Reading system
// params needs SceAppUtil loaded+inited; any failure falls back to en-US.
extern "C" uint32_t d2vita_sys_lcid(void) {
    static uint32_t cached = 0; if (cached) return cached;
    static bool inited = false;
    if (!inited) { sceSysmoduleLoadModule(SCE_SYSMODULE_APPUTIL);
        SceAppUtilInitParam ip; SceAppUtilBootParam bp;
        memset(&ip, 0, sizeof ip); memset(&bp, 0, sizeof bp);
        sceAppUtilInit(&ip, &bp); inited = true; }
    int lang = SCE_SYSTEM_PARAM_LANG_ENGLISH_US;
    if (sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_LANG, &lang) < 0)
        lang = SCE_SYSTEM_PARAM_LANG_ENGLISH_US;
    uint32_t lc;
    switch (lang) {
        case SCE_SYSTEM_PARAM_LANG_JAPANESE:       lc = 0x0411; break;
        case SCE_SYSTEM_PARAM_LANG_FRENCH:         lc = 0x040C; break;
        case SCE_SYSTEM_PARAM_LANG_SPANISH:        lc = 0x0C0A; break;
        case SCE_SYSTEM_PARAM_LANG_GERMAN:         lc = 0x0407; break;
        case SCE_SYSTEM_PARAM_LANG_ITALIAN:        lc = 0x0410; break;
        case SCE_SYSTEM_PARAM_LANG_DUTCH:          lc = 0x0413; break;
        case SCE_SYSTEM_PARAM_LANG_PORTUGUESE_PT:  lc = 0x0816; break;
        case SCE_SYSTEM_PARAM_LANG_RUSSIAN:        lc = 0x0419; break;
        case SCE_SYSTEM_PARAM_LANG_KOREAN:         lc = 0x0412; break;
        case SCE_SYSTEM_PARAM_LANG_CHINESE_T:      lc = 0x0404; break;
        case SCE_SYSTEM_PARAM_LANG_CHINESE_S:      lc = 0x0804; break;
        case SCE_SYSTEM_PARAM_LANG_FINNISH:        lc = 0x040B; break;
        case SCE_SYSTEM_PARAM_LANG_SWEDISH:        lc = 0x041D; break;
        case SCE_SYSTEM_PARAM_LANG_DANISH:         lc = 0x0406; break;
        case SCE_SYSTEM_PARAM_LANG_NORWEGIAN:      lc = 0x0414; break;
        case SCE_SYSTEM_PARAM_LANG_POLISH:         lc = 0x0415; break;
        case SCE_SYSTEM_PARAM_LANG_PORTUGUESE_BR:  lc = 0x0416; break;
        case SCE_SYSTEM_PARAM_LANG_ENGLISH_GB:     lc = 0x0809; break;
        case SCE_SYSTEM_PARAM_LANG_TURKISH:        lc = 0x041F; break;
        case SCE_SYSTEM_PARAM_LANG_ENGLISH_US:
        default:                                   lc = 0x0409; break;
    }
    cached = lc; return lc;
}

// Timezone bias in minutes (Windows sense: UTC = local + Bias). Derived from the
// console's own clock (local vs UTC), so the reported offset is the user's real one.
extern "C" int32_t d2vita_sys_tzbias(void) {
    SceRtcTick utc, local;
    if (sceRtcGetCurrentTick(&utc) < 0) return 0;
    if (sceRtcConvertUtcToLocalTime(&utc, &local) < 0) return 0;
    long long diff_us = (long long)utc.tick - (long long)local.tick;   // Bias = UTC - local
    return (int32_t)(diff_us / 1000000 / 60);
}
#endif // __vita__
