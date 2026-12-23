#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <errno.h>
#include <setjmp.h>
#include <time.h>       /* clock_gettime: D2_PROLOG_THROTTLE (see the PROLOG site) */

#include "debug.h"
#include "box86context.h"
#include "dynarec.h"
#include "emu/x86emu_private.h"
#include "tools/bridge_private.h"
#include "x86run.h"
#include "x86emu.h"
#include "box86stack.h"
#include "callback.h"
#include "emu/x86run_private.h"
#include "x86trace.h"
#include "threads.h"
#ifdef DYNAREC
#include "dynablock.h"
#include "dynablock_private.h"
#include "bridge.h"
#include "custommem.h"
void x86test_check(x86emu_t* ref, uintptr_t ip);
#endif

// D2Vita preemption seam (implemented in src/dynarec86/dyn86.c)
extern int dyn86_should_break(void);
// D2Vita (lot eviction JIT) : compteurs partages, definis dans custommem.c et
// dynablock.c — voir le commentaire au site d'incrementation plus bas.
extern uint32_t dyn86_jit_allocfail;
extern uint32_t dyn86_ev_fatal;
extern uint32_t dyn86_ev_oomexit;
extern uint32_t dyn86_ev_reclaimed;
extern uint32_t dyn86_trap_lo;
extern uint32_t dyn86_trap_hi;
extern uint32_t dyn86_trap_sentinel;
extern int  dyn86_evict_armed(void);
extern int  dyn86_pool_near_full(void);
extern void dyn86_ev_dump(const char* what);
/* Combien de sorties reprenables d'affilee un meme fil peut obtenir avant
 * qu'on renonce. Voir le commentaire au site : c'est la borne qui interdit
 * d'echanger un plantage contre un gel. */
#define DYN86_OOM_EXITS 192     /* releve depuis 64 en meme temps que
                                 * DYN86_EV_ROUNDS (dynablock.c) — meme
                                 * raison, meme date */

#ifdef ARM
void arm_prolog(x86emu_t* emu, void* addr) EXPORTDYN;
void arm_epilog() EXPORTDYN;
void arm_epilog_fast() EXPORTDYN;
#endif

#ifdef DYNAREC
#ifdef HAVE_TRACE
#include "elfloader.h"
uintptr_t getX86Address(dynablock_t* db, uintptr_t arm_addr);
#endif
extern uintptr_t dyn86_eiptrap;
extern uintptr_t dyn86_eiptrap2;
__attribute__((weak)) uint32_t d2rt_sw_seq = 0;   // strong def in sched_cooperative.cpp
// D2Vita transfer ring: last 64 control transfers, fed from BOTH places guest
// control becomes visible — LinkNext (a chain to a target that has no block yet)
// and dyn86_xfer_note (a trap return, which Bridge applies straight to the
// emulator's EIP). It is NOT a complete history: blocks that are already
// translated chain ARM->ARM and never funnel, so consecutive entries can be far
// apart in time and `via` is only the last FUNNEL-VISIBLE target (D2_NOLINK=1
// widens it to every chain). Dumped via dyn86_dump_xfer() at NOBLOCK/ABORT and
// at the runexe stop.
// ARMED BY DEFAULT (D2_XFERTRACE=0 disarms): the ring is the only thing that can
// name the instruction behind a jump to a bad target, and a run that has to be
// re-made with an env var set is a run that does not exist when you need it.
// Cost per funnel transfer is three stores and an increment — the block lookup
// happens at DUMP time, not here — so this stays cheap enough to leave on.
int dyn86_xfertrace = -1;
/* {src: guest eip of the transferring instruction, target eip, esp, via} */
static uint32_t g_xf[64][4];
static uint32_t g_xfnat[64];      /* native source, kept when src cannot resolve */
static uint32_t g_xffrom[64];     /* FIRST target of a collapsed run (the walk's entry) */
static uint32_t g_xfstep[64];     /* collapsed fall-through steps folded in */
static int g_xfi = 0;
static uint32_t g_xfseen = 0;
static uint32_t g_xflat = 0;      /* last target, whatever happened to it */
static int g_xfdumped = 0;
/* D2Vita : POURQUOI la derniere chaine a ete refusee. LinkNext renvoie
 * arm_epilog pour trois causes distinctes, et une cible refusee sans raison
 * nommee se lit comme un plantage du traducteur. */
static const char* g_xfreason[64];
/* D2Vita : zone de la sonde RETN (voir dynarec_arm_helper.h) et cible invite
 * dont l'entree de table etait NULLE (garde de saut indirect). Ecrites par du
 * code GENERE, lues au vidage : volatiles, et jamais modifiees ici. */
volatile uint32_t dyn86_retn_probe_slot[8];
volatile uint32_t dyn86_nulldispatch_target[2];
static int g_retnprobe_done = 0;   /* la sonde ne rapporte qu'UNE fois */
dynablock_t* FindDynablockFromNativeAddress(void* p);
// Strong def in the port (tools/rt_boot.cpp): one line to crash.log AND to
// boot_progress.txt. Weak so the engine still links standalone.
void d2rt_xfer_log(const char* msg) __attribute__((weak));
// Same weak engine symbol, declared here too: this file compiles as C, where a
// use before the later declaration is an implicit-declaration error.
void wx86_vita_progress_c(const char* msg);
static void xfer_log(const char* m){
    if(d2rt_xfer_log) d2rt_xfer_log(m); else wx86_vita_progress_c(m); }
// dynablock.c maps a native PC back to its guest instruction. Declared only
// inside #ifdef HAVE_TRACE above, and defined only in those builds, so this is a
// WEAK reference: a build without it must still link, and the call site below
// checks for NULL. Without it `src` falls back to the block's entry address,
// which is still an instruction boundary you can disassemble.
uintptr_t getX86Address(dynablock_t* db, uintptr_t arm_addr) __attribute__((weak));
// One ring slot. `nat` is the native source kept for the unresolved case, `src`
// the exact guest instruction.
static void xfer_push(uint32_t src, uint32_t nat, uint32_t to, uint32_t esp)
{
    /* FALL-THROUGH WALK, folded: when the CPU ends up rendering DATA as code
     * (zero bytes decode to `add [eax],al`, 2 bytes each) every instruction is a
     * fresh target 1..16 bytes past the previous one with the stack untouched.
     * Recording each of them spends the whole ring on the walk and hides the ONE
     * transfer that entered it, so extend the previous entry and keep the
     * original target in g_xffrom[]. */
    const int prev = (g_xfi+63)&63;
    if(g_xfseen && esp && esp == g_xf[prev][2] && to > g_xf[prev][1]
       && (to - g_xf[prev][1]) <= 16u) {
        g_xf[prev][1] = to;
        if(g_xfstep[prev] != 0xFFFFFFFFu) g_xfstep[prev]++;
    } else {
        uint32_t* R = g_xf[g_xfi];
        R[0] = src; R[1] = to; R[2] = esp; R[3] = g_xflat;
        g_xfnat[g_xfi] = nat; g_xffrom[g_xfi] = to; g_xfstep[g_xfi] = 0;
        g_xfreason[g_xfi] = 0;
        g_xfi = (g_xfi+1)&63;
    }
    g_xflat = to; ++g_xfseen;
}
/* La raison attachee a l'entree que LinkNext vient d'ecrire. Une chaine
 * repliee (marche de repli) garde l'index de tete, donc la raison tombe sur
 * l'entree imprimee — celle qui nomme la transition fautive. */
static void xfer_reason(const char* why)
{
    if(!g_xfseen) return;
    g_xfreason[(g_xfi+63)&63] = why;
}
/* Trap returns enter here: Bridge sets the emulator's EIP directly
 * (trap_epilogue), so they never pass through LinkNext — without this the ring
 * stopped at the trap slot and `via` stayed stale afterwards, which is exactly
 * what 0.2.3+4fdd6f62f25c showed (via=0f2002b0 on a fault that happened after
 * the trap returned). */
void dyn86_xfer_note(uint32_t src, uint32_t to, uint32_t esp)
{
    if(dyn86_xfertrace<0){ const char* e=getenv("D2_XFERTRACE");
        dyn86_xfertrace = (e && atoi(e)==0) ? 0 : 1; }
    if(dyn86_xfertrace<=0) return;
    xfer_push(src, 0, to, esp);
}
void dyn86_dump_xfer(void)
{
    // printf_log() is compiled to nothing in this build (shim/debug.h), which is
    // WHY this ring never appeared in any log: the dump had no working sink.
    if(dyn86_xfertrace<0) dyn86_xfertrace = 1;
    if(dyn86_xfertrace<=0) { xfer_log("[xfer] anneau DESARME (D2_XFERTRACE=0)"); return; }
    if(!g_xfseen) { xfer_log("[xfer] anneau vide — aucune transition par le funnel"); return; }
    if(g_xfdumped) return;                  /* three fault paths call this */
    g_xfdumped = 1;
    char m[256];
    snprintf(m, sizeof m, "=== [xfer] %u transitions vues, anneau 64 (src via -> cible esp) ===",
             (unsigned)g_xfseen);
    xfer_log(m);
    for(int k=0;k<64;k++){
        int i=(g_xfi+k)&63; uint32_t* R=g_xf[i];
        if(!R[0] && !R[1]) continue;
        const char* last = (i==((g_xfi+63)&63)) ? "  <== DERNIER (celui qui a echoue)" : "";
        if(g_xfstep[i])
            snprintf(m, sizeof m,
                     "  [xfer] src=%08x via=%08x -> de %08x a %08x (%u pas, esp=%08x) marche%s",
                     (unsigned)R[0], (unsigned)R[3], (unsigned)g_xffrom[i], (unsigned)R[1],
                     (unsigned)(g_xfstep[i]+1u), (unsigned)R[2], last);
        else
            snprintf(m, sizeof m, "  [xfer] src=%08x via=%08x -> to=%08x esp=%08x%s%s",
                     (unsigned)R[0], (unsigned)R[3], (unsigned)R[1], (unsigned)R[2],
                     R[0] ? "" : " (src non resolu)", last);
        xfer_log(m);
        if(!R[0]){ snprintf(m, sizeof m, "         nat=%08x", (unsigned)g_xfnat[i]); xfer_log(m); }
        if(g_xfreason[i]){ snprintf(m, sizeof m, "         raison=%s", g_xfreason[i]); xfer_log(m); }
    }
    /* The word at esp is the return address of the CALL (or the saved EIP) that
     * put the guest on that target — the one fact the ring cannot hold when the
     * target had no block to enter. Same protection gating as the eiptrap dump:
     * a raw read of an unmapped guest VA host-faults inside the diagnostic. */
    {   const uint32_t esp = g_xf[(g_xfi+63)&63][2]; uint32_t r0 = 0;
        if(esp >= 0x1000u && esp <= 0x7FFFFFEFu && getProtection((uintptr_t)esp))
            r0 = *(uint32_t*)DYN86_G2H(esp);
        snprintf(m, sizeof m, "  [xfer] dernier: [esp]=%08x — retour de l'appel entre dans la cible",
                 (unsigned)r0);
        xfer_log(m); }
    /* D2Vita garde de saut indirect : la cible nommee ici avait une entree de
     * table NULLE et a ete renvoyee vers arm_next (D2_NULL_ENTRY_GUARD), donc
     * la chaine corrigee apparait AUSSI dans l'anneau, comme un defaut de bloc. */
    if(dyn86_nulldispatch_target[0]) {
        snprintf(m, sizeof m,
                 "  [xfer] garde: entree de table NULL pour la cible %08x — chaine renvoyee vers arm_next",
                 (unsigned)dyn86_nulldispatch_target[0]);
        xfer_log(m);
    }
}

/* ---- D2Vita : sonde RETN (D2_RETNPROBE) --------------------------------
 * La declaration et le raisonnement sont dans dynarec_arm_helper.h. Ce qui
 * suit est appele DEPUIS du code genere, donc avec les huit registres invites
 * vivants : rien ici ne touche a l'etat invite, tout vient de la zone hote que
 * le RETN vient d'ecrire. */
int dyn86_retnprobe_arm(uint32_t block_va)
{
    static int target = -2;
    if(target == -2) {
        const char* e = getenv("D2_RETNPROBE");
        const unsigned long v = (e && *e) ? strtoul(e, NULL, 0) : 0ul;
        /* 0 = eteinte, 1 = tous les blocs, autre = entree de bloc precise.
         * Reponse UNIQUE, lue une fois : les quatre passes du traducteur
         * doivent emettre la meme taille, sinon le bloc est annule. */
        target = (v == 1ul) ? 1 : (v >= 0x1000ul ? (int)v : 0);
    }
    if(target == 0) return 0;
    if(target == 1) return 1;
    return ((uint32_t)target == block_va);
}
void dyn86_retn_probe_dump(x86emu_t* emu)
{
    (void)emu;
    if(g_retnprobe_done) return;      /* UNE fois : un retour par bloc arme */
    g_retnprobe_done = 1;
    const uint32_t esp0 = dyn86_retn_probe_slot[0];
    const uint32_t ret0 = dyn86_retn_probe_slot[1];
    const uint32_t esp1 = dyn86_retn_probe_slot[2];
    const uint32_t nimm = dyn86_retn_probe_slot[3];
    const uint32_t blk  = dyn86_retn_probe_slot[4];
    const uint32_t eipr = dyn86_retn_probe_slot[7];
    char m[256];
    snprintf(m, sizeof m,
             "[retnprobe] blk=%08x ret n=%02x : esp_avant=%08x [esp]=%08x esp_apres=%08x eip_reg=%08x",
             (unsigned)blk, (unsigned)nimm, (unsigned)esp0, (unsigned)ret0,
             (unsigned)esp1, (unsigned)eipr);
    xfer_log(m);
    /* Fenetre de pile BORNEE : les mots au-dessus de l'adresse de retour sont
     * les arguments pousses par l'appelant. Toute lecture invite est gatee sur
     * getProtection() : un trou non mappe ferait faute DANS le diagnostic. */
    if(esp0 >= 0x1000u && esp0 <= 0x7FFFFFEFu &&
       getProtection((uintptr_t)esp0) && getProtection((uintptr_t)esp0 + 28u)) {
        const uint32_t* s = (const uint32_t*)DYN86_G2H(esp0);
        snprintf(m, sizeof m, "  [retnprobe] pile  %08x %08x %08x %08x %08x %08x %08x %08x",
                 (unsigned)s[0], (unsigned)s[1], (unsigned)s[2], (unsigned)s[3],
                 (unsigned)s[4], (unsigned)s[5], (unsigned)s[6], (unsigned)s[7]);
        xfer_log(m);
    } else
        xfer_log("  [retnprobe] pile illisible (bornee)");
    /* Trace de transfert : les dernieres entrees de l'anneau qui ont mene ici. */
    for(int k = 6; k >= 1; --k) {
        const int i = (g_xfi - k) & 63;
        const uint32_t* R = g_xf[i];
        if(!R[0] && !R[1]) continue;
        snprintf(m, sizeof m, "  [retnprobe] fil-%d src=%08x via=%08x -> to=%08x esp=%08x%s",
                 k, (unsigned)R[0], (unsigned)R[3], (unsigned)R[1], (unsigned)R[2],
                 R[0] ? "" : " (src non resolu)");
        xfer_log(m);
    }
}

extern uint32_t dyn86_meta_allocfail;
const char* dyn86_noblock_reason(uintptr_t eip)
{
    static char reason[192];
    if(eip == 0) {
        snprintf(reason, sizeof(reason),
                 "bad guest control target: NULL EIP (no valid dynablock, done=0)");
        return reason;
    }
    if(dyn86_fill_reason_addr == eip && dyn86_fill_reason != DYN86_FILL_OK) {
        const char* detail = "unknown FillBlock failure";
        switch(dyn86_fill_reason) {
            case DYN86_FILL_PASS0_ABORT: detail = "FillBlock pass0 aborted"; break;
            case DYN86_FILL_PASS1_ABORT: detail = "FillBlock pass1 aborted"; break;
            case DYN86_FILL_PASS2_ABORT: detail = "FillBlock pass2 aborted"; break;
            case DYN86_FILL_PASS3_ABORT: detail = "FillBlock pass3 aborted"; break;
            case DYN86_FILL_CURRENT_HELPER: detail = "FillBlock cancelled because another filler is active"; break;
            case DYN86_FILL_JIT_ALLOC: detail = "JIT executable allocation refused"; break;
            case DYN86_FILL_HASH_CHANGED: detail = "guest code changed during FillBlock (hash mismatch)"; break;
            case DYN86_FILL_PASS_SIZE: detail = "pass2/pass3 ARM size mismatch"; break;
            case DYN86_FILL_SEGFAULT: detail = "FillBlock guest-memory segfault cancelled the block"; break;
            case DYN86_FILL_EMPTY: detail = "empty/forbidden target block has no translated body"; break;
            case DYN86_FILL_META_ALLOC: detail = "dynablock metadata allocation refused"; break;
            default: break;
        }
        if(dyn86_fill_reason == DYN86_FILL_JIT_ALLOC ||
           dyn86_fill_reason == DYN86_FILL_META_ALLOC)
            snprintf(reason, sizeof(reason), "allocator exhaustion: %s at 0x%08x (done=0)",
                     detail, (unsigned)eip);
        else
            snprintf(reason, sizeof(reason), "non-allocator no-block: %s at 0x%08x (done=0)",
                     detail, (unsigned)eip);
        return reason;
    }
    if(dyn86_jit_allocfail)
        snprintf(reason, sizeof(reason),
                 "allocator exhaustion: JIT arena allocation refused (eip=0x%08x, done=0)",
                 (unsigned)eip);
    else if(dyn86_meta_allocfail)
        snprintf(reason, sizeof(reason),
                 "allocator exhaustion: dynablock metadata allocation refused (eip=0x%08x, done=0)",
                 (unsigned)eip);
    else
        snprintf(reason, sizeof(reason),
                 "non-allocator no-block: no valid dynablock/published body at 0x%08x (done=0)",
                 (unsigned)eip);
    return reason;
}
/* Journal du moteur (src/platform/vita_host.h) : reference FORTE, meme
 * bibliotheque. Portait le prefixe du premier consommateur en lien faible. */
void wx86_vita_progress_c(const char* msg);
// D2Vita eiptrap silent ring: every chain to dyn86_eiptrap records the live
// register file here (no I/O — printing at the race window suppresses the race);
// dyn86_dump_eipring() is called by rt_boot's Crash.txt hook at a Fog Halt.
static uint32_t g_eipring[32][16];
static int g_eipi = 0;
void dyn86_dump_eipring(void)
{
    fprintf(stderr, "=== [eipring] last %d chains to %08x (total seen: see #) ===\n",
            g_eipi < 32 ? g_eipi : 32, (uint32_t)dyn86_eiptrap);
    for(int k=0;k<32;k++){ int i=(g_eipi+k)&31; uint32_t* R=g_eipring[i]; if(!R[0]) continue;
        char m[224];
        snprintf(m, sizeof m, "[eipring#%u%s] ret=%08x eax=%08x ecx=%08x edx=%08x ebx=%08x esi=%08x edi=%08x esp=%08x ebp=%08x args: %08x %08x %08x %08x %08x sw=%u",
                 R[0]&0x7FFFFFFFu,(R[0]&0x80000000u)?"B":"A",R[1],R[2],R[3],R[4],R[5],R[6],R[7],R[8],R[9],
                 R[10],R[11],R[12],R[13],R[14],R[15]);
        fprintf(stderr, "%s\n", m);
        wx86_vita_progress_c(m);
    }
    fflush(stderr);
}
void* LinkNext(x86emu_t* emu, uintptr_t addr, void* x2)
{
    // D2Vita preemption seam: chains to not-yet-translated targets (and, with
    // D2_NOLINK=1, ALL chains) funnel through here; dyn86_should_break()
    // (explicit stop flag) diverts to the epilog with quit set, leaving emu
    // resumable at EIP=addr. The periodic quantum lives in the block-entry
    // budget, not here (see src/dynarec86/dyn86.h).
    if(dyn86_should_break()) {
        emu->quit = 1;
        return arm_epilog;
    }
    /* D2Vita appel sauvage (2026-12-13) : une cible que le CPU ne doit jamais
     * executer arrive ici. L'arret AOE venait de `call [eax+0x48]` (invite
     * 0x04ecec5) avec eax = [[objet+0x40]] = 0 ; le dynarec a ensuite decode la
     * page zero comme du code, et le rapport a nomme 0x00000001. Le code
     * invite ne vit jamais sous 0x10000 (le tas commence a 0x20000, la page 0
     * est la TIB), donc une telle cible est toujours un pointeur pourri.
     * On rapporte la cible, le site exact et la pile, et on garde l'arret
     * propre du port : rien n'est execute. D2_BADCALL=0 rend la sonde muette.
     * Les registres de emu peuvent etre perimes hors build de diagnostic (voir
     * le commentaire de l'eiptrap), donc la pile n'est imprimee que si son
     * premier mot ressemble vraiment a une adresse de code invite. */
    if(addr < 0x10000u) {
        static int badcap = -1, badn = 0;
        if(badcap < 0){ const char* e = getenv("D2_BADCALL"); badcap = (e && atoi(e) == 0) ? 0 : 8; }
        if(badn < badcap) {
            const uintptr_t nat = (uintptr_t)x2 - 8;
            dynablock_t* sb = FindDynablockFromNativeAddress((void*)nat);
            uint32_t site = 0;
            if(sb && getX86Address){
                uintptr_t a = (uintptr_t)getX86Address(sb, nat);
                if(!a || a == (uintptr_t)-1) a = (uintptr_t)sb->x86_addr;
                site = (uint32_t)a;
            }
            const uint32_t esp0 = R_ESP;
            uint32_t s0=0, s1=0, s2=0, s3=0;
            if(getProtection((uintptr_t)esp0) && getProtection((uintptr_t)esp0+12)){
                const uint32_t* q = (const uint32_t*)DYN86_G2H(esp0);
                s0=q[0]; s1=q[1]; s2=q[2]; s3=q[3];
            }
            char m[224], st[64];
            if(s0 >= 0x03900000u && s0 < 0x04210000u)
                snprintf(st, sizeof st, "%08x,%08x,%08x,%08x", s0, s1, s2, s3);
            else
                snprintf(st, sizeof st, "? (registres perimes)");
            snprintf(m, sizeof m, "[badcall] cible=%08x site=%08x esp=%08x pile=%s%s",
                     (uint32_t)addr, site, esp0, st,
                     (badn + 1 == badcap) ? " (suite muette)" : "");
            fprintf(stderr, "%s\n", m);
            wx86_vita_progress_c(m);
            fflush(stderr);
        }
        ++badn;
    }
    // D2Vita transfer ring: record {src block, target, esp} for the fault dump.
    if(dyn86_xfertrace<0){ const char* e=getenv("D2_XFERTRACE");   /* absent = armed */
        dyn86_xfertrace = (e && atoi(e)==0) ? 0 : 1; }
    if(dyn86_xfertrace) {
        /* FALL-THROUGH WALK, folded: when the CPU ends up rendering DATA as code
         * (zero bytes decode to `add [eax],al`, 2 bytes each) every instruction
         * is a fresh target 1..16 bytes past the previous one with the stack
         * untouched. Recording each of them spends the whole ring on the walk and
         * hides the ONE transfer that entered it. So extend the previous entry
         * and count the steps; `via` then still names the block that jumped. */
        /* Resolve the source NOW, not at dump time: a block can be freed or
         * retargeted before the dump — that is how every entry of the previous
         * ring read src=00000000 — and this funnel is rare (1071 transfers over
         * 26 s of AOE), so one lookup per transfer costs nothing. getX86Address
         * turns the native return site into the exact guest instruction that
         * performed the transfer, which is the answer this ring exists for. */
        const uintptr_t nat = (uintptr_t)x2-8;
        dynablock_t* sb = FindDynablockFromNativeAddress((void*)nat);
        if(!sb) sb = FindDynablockFromNativeAddress((void*)x2);
        uint32_t sx = 0;
        if(sb){
            uintptr_t a = 0;
            if(getX86Address){
                a = (uintptr_t)getX86Address(sb, nat);
                if(!a || a == (uintptr_t)-1) a = (uintptr_t)getX86Address(sb, (uintptr_t)x2);
            }
            if(!a || a == (uintptr_t)-1) a = (uintptr_t)sb->x86_addr;
            sx = (uint32_t)a;
        }
        xfer_push(sx, (uint32_t)nat, (uint32_t)addr, R_ESP);
    }
    // D2_EIPTRAP diag: report who chains into the suspect address (wild jump
    // through a corrupted function pointer lands here first).
    if((dyn86_eiptrap && addr==dyn86_eiptrap) || (dyn86_eiptrap2 && addr==dyn86_eiptrap2)) {
        static int hits = 0;
        static int cap = -1;
        if(cap<0){ const char* e=getenv("D2_EIPTRAP_N"); cap=e?atoi(e):4; }
        ++hits;
        // Always record into the silent ring (see dyn86_dump_eipring above);
        // the stderr prints below stay capped by D2_EIPTRAP_N (0 = fully silent).
        {
            uint32_t esp0 = R_ESP, r0 = 0;
            if(getProtection((uintptr_t)esp0)) r0 = *(uint32_t*)DYN86_G2H(esp0);
            uint32_t* R = g_eipring[g_eipi & 31]; g_eipi++;
            R[0]=(uint32_t)hits | (addr==dyn86_eiptrap2 ? 0x80000000u : 0u); R[1]=r0; R[2]=R_EAX; R[3]=R_ECX; R[4]=R_EDX;
            R[5]=R_EBX; R[6]=R_ESI; R[7]=R_EDI; R[8]=esp0; R[9]=R_EBP;
            // Top 6 stack dwords after the return address ([esp+4..+0x18]): the
            // pushed arguments of the trapped call — lets the ring capture the
            // full argument vector for any trapped call site.
            {
                if(getProtection((uintptr_t)esp0) && getProtection((uintptr_t)esp0+28)){
                    uint32_t* q = (uint32_t*)DYN86_G2H(esp0+4);
                    R[10]=q[0]; R[11]=q[1]; R[12]=q[2]; R[13]=q[3]; R[14]=q[4];
                } else R[10]=R[11]=R[12]=R[13]=R[14]=0xDEADDEADu;
                R[15]=d2rt_sw_seq;   // scheduler-event timestamp (which slice)
            }
        }
        if(hits<=cap) {
            dynablock_t* db = FindDynablockFromNativeAddress((void*)((uintptr_t)x2-8));
            // Registers are LIVE only in a diag build where arm_next.S STMs the
            // register file into the emu before LinkNext; stale otherwise.
            // Every guest deref below is gated on getProtection(guest va): sparse
            // layouts have unmapped holes below any fixed bound, and a raw read
            // there host-faults inside this very diagnostic (seen live).
            uint32_t esp = R_ESP, ret0 = 0;
            if(getProtection((uintptr_t)esp)) ret0 = *(uint32_t*)DYN86_G2H(esp);
            char m[224];
            snprintf(m, sizeof m, "[eiptrap#%d] to %08x from blk %08x ret=%08x eax=%08x ecx=%08x edx=%08x ebx=%08x esi=%08x edi=%08x esp=%08x ebp=%08x",
                     hits, (uint32_t)addr, db?(uint32_t)(uintptr_t)db->x86_addr:0, ret0,
                     R_EAX, R_ECX, R_EDX, R_EBX, R_ESI, R_EDI, esp, R_EBP);
            fprintf(stderr, "%s\n", m);
            wx86_vita_progress_c(m);
            if(getProtection((uintptr_t)esp) && getProtection((uintptr_t)esp+28)) {
                uint32_t* s = (uint32_t*)DYN86_G2H(esp);
                fprintf(stderr, "  [stack] %08x %08x %08x %08x %08x %08x %08x %08x\n",
                        s[0],s[1],s[2],s[3],s[4],s[5],s[6],s[7]);
            }
            const struct { const char* n; uint32_t v; } RG[4] = {
                {"ecx",R_ECX},{"ebx",R_EBX},{"eax",R_EAX},{"esi",R_ESI}};
            for(int k=0;k<4;k++){ uint32_t b=RG[k].v;
                if(b && getProtection((uintptr_t)b) && getProtection((uintptr_t)b+60)) {
                    uint32_t* p = (uint32_t*)DYN86_G2H(b);
                    for(int r=0;r<2;r++)
                        fprintf(stderr, "  [@%s+%02x] %08x %08x %08x %08x %08x %08x %08x %08x\n",
                                RG[k].n, r*32, p[r*8+0],p[r*8+1],p[r*8+2],p[r*8+3],
                                p[r*8+4],p[r*8+5],p[r*8+6],p[r*8+7]);
                }
            }
            fflush(stderr);
        }
    }
    #ifdef HAVE_TRACE
    if(!addr) {
        x2-=8;  // actual PC is 2 instructions ahead
        dynablock_t* db = FindDynablockFromNativeAddress(x2);
        void* x86addr = db?(void*)getX86Address(db, (uintptr_t)x2):NULL;
        const char* pcname = getAddrFunctionName((uintptr_t)x86addr);
        printf_log(LOG_NONE, "Warning, jumping to NULL address from %p (db=%p, x86addr=%p/%s)\n", x2, db, x86addr, pcname);
    }
    #endif
    void * jblock;
    dynablock_t* block = NULL;
    if(hasAlternate((void*)addr)) {
        printf_log(LOG_INFO, "Jmp address has alternate: %p", (void*)addr);
        addr = (uintptr_t)getAlternate((void*)addr);
        R_EIP = addr;
        printf_log(LOG_INFO, " -> %p\n", (void*)addr);
        block = DBGetBlock(emu, addr, 1);
    } else
        block = DBGetBlock(emu, addr, 1);
    if(!block) {
        xfer_reason("defaut de bloc : DBGetBlock n'a rien rendu");
        // no block, let link table as is...
        #ifdef HAVE_TRACE
        if(LOG_INFO<=box86_dynarec_log) {
            if(checkInHotPage(addr)) {
                dynarec_log(LOG_INFO, "Not trying to run a block from a Hotpage at %p\n", (void*)addr);
            } else {
                dynablock_t* db = FindDynablockFromNativeAddress(x2-4);
                elfheader_t* h = FindElfAddress(my_context, (uintptr_t)x2-4);
                dynarec_log(LOG_INFO, "Warning, jumping to a no-block address %p from %p (db=%p, x86addr=%p(elf=%s))\n", (void*)addr, x2-4, db, db?(void*)getX86Address(db, (uintptr_t)x2-4):NULL, h?ElfName(h):"(none)");
            }
        }
        #endif
        //tableupdate(arm_epilog, addr, table);
        return arm_epilog;
    }
    if(!block->done) {
        xfer_reason("bloc pas termine (done=0)");
        // not finished yet... leave linker
        //tableupdate(arm_linker, addr, table);
        return arm_epilog;
    }
    if(!(jblock=block->block)) {
        xfer_reason("corps natif NULL (done=1, aucun code a sauter)");
        // null block, but done: go to epilog, no linker here
        return arm_epilog;
    }
    //dynablock_t *father = block->father?block->father:block;
    // D2Vita eiptrap per-call funnel: put the trapped address's jump-table entry
    // back on the block's jmpnext stub so EVERY future chain to it re-enters
    // LinkNext (stock behaviour only traps the FIRST entry, before the direct
    // link is published). Diagnostic-only; costs one arm_next bounce per call
    // for that single address.
    if(((dyn86_eiptrap && addr==dyn86_eiptrap) || (dyn86_eiptrap2 && addr==dyn86_eiptrap2)) && block->jmpnext) {
        uintptr_t* je = (uintptr_t*)getJumpTableAddress(addr);
        if(je) *je = (uintptr_t)block->jmpnext;
    }
    return jblock;
}
#endif

#if defined(__vita__)
#define JUMPBUFF jmp_buf         /* matches x86emu_private.h (newlib compat) */
#elif defined(ANDROID)
#define JUMPBUFF sigjmp_buf
#else
#define JUMPBUFF struct __jmp_buf_tag
#endif

void DynaCall(x86emu_t* emu, uintptr_t addr)
{
    uint32_t old_esp = R_ESP;
    uint32_t old_ebx = R_EBX;
    uint32_t old_edi = R_EDI;
    uint32_t old_esi = R_ESI;
    uint32_t old_ebp = R_EBP;
    uint32_t old_eip = R_EIP;
    // save defered flags
    defered_flags_t old_df = emu->df;
    uint32_t old_op1 = emu->op1;
    uint32_t old_op2 = emu->op2;
    uint32_t old_res = emu->res;
    // uc_link
    i386_ucontext_t* old_uc_link = emu->uc_link;
    emu->uc_link = NULL;

    PushExit(emu);
    R_EIP = addr;
    emu->df = d_none;
    DynaRun(emu);
    emu->quit = 0;  // reset Quit flags...
    emu->df = d_none;
    emu->uc_link = old_uc_link;
    if(emu->flags.quitonlongjmp && emu->flags.longjmp) {
        if(emu->flags.quitonlongjmp==1)
            emu->flags.longjmp = 0;   // don't change anything because of the longjmp
    } else {
        // restore defered flags
        emu->df = old_df;
        emu->op1 = old_op1;
        emu->op2 = old_op2;
        emu->res = old_res;
        // and the old registers
        R_EBX = old_ebx;
        R_EDI = old_edi;
        R_ESI = old_esi;
        R_EBP = old_ebp;
        R_ESP = old_esp;
        R_EIP = old_eip;  // and set back instruction pointer
    }
}

int my_setcontext(x86emu_t* emu, void* ucp);
int DynaRun(x86emu_t* emu)
{
    /* D2Vita (lot eviction JIT) — MARQUE DE GRACE, entree.
     * « Ce fil est dans du code traduit » est exactement « ce fil est dans une
     * activation de DynaRun » : un trap fait SORTIR DynaRun (le shim est
     * depeche par CpuBox86::run() APRES le retour), donc un fil bloque dans
     * WaitForSingleObject est deja hors de portee. Le predicat est
     * CONSERVATEUR — il inclut aussi le temps passe dans DBGetBlock/LinkNext/
     * FillBlock — ce qui est voulu : ces chemins-la manipulent des
     * dynablock_t* qu'il faut proteger tout autant que les PC ARM.
     * Cout : deux incrementations d'un champ deja chaud, une fois par
     * activation (~30-100k/s, soit par TRAP, jamais par bloc). Pas de
     * barriere memoire ici : l'ordre necessaire vient de mutex_dyndump, cf.
     * dyn86_grace_passed() dans dynablock.c. */
    { volatile uint32_t* pd = &emu->dyn86_rundepth; *pd = *pd + 1; }
    // prepare setjump for signal handling
    JUMPBUFF jmpbuf[1] = {0};
    int skip = 0;
    JUMPBUFF *old_jmpbuf = emu->jmpbuf;
    uintptr_t old_savesp = emu->xSPSave;
    emu->flags.jmpbuf_ready = 0;

    while(!(emu->quit)) {
        // D2Vita perf: the sigsetjmp arming (upstream: signal-handler recovery)
        // is DEAD WEIGHT here — nothing in this tree sets flags.need_jmpbuf or
        // siglongjmps to emu->jmpbuf (the FillBlock cancel path uses its own
        // dynarec_jmpbuf, dynablock.c). One sigsetjmp per DynaRun re-entry =
        // one sigprocmask syscall per OS-shim trap (~30-100k/s). Verified by
        // grep across third_party/ + src/runtime/: zero setters, zero longjmp
        // users. `skip` stays 0 (its only role was resuming after a longjmp).
        (void)jmpbuf;
        if(emu->flags.need_jmpbuf)
            emu->flags.need_jmpbuf = 0;

#ifndef DYNAREC
        Run(emu, 0);
#else
        if(!box86_dynarec)
            Run(emu, 0);
        else {
            if(dyn86_trap_lo && R_EIP >= dyn86_trap_lo && R_EIP < dyn86_trap_hi) {
                static uint32_t g_last_trap_eip = 0;
                if(g_last_trap_eip != R_EIP) {
                    g_last_trap_eip = R_EIP;
                    char t[192];
                    snprintf(t, sizeof t,
                             "[trap-window] pre-fill check eip=0x%08x window=0x%08x..0x%08x sentinel=%s",
                             (unsigned)R_EIP, (unsigned)dyn86_trap_lo, (unsigned)dyn86_trap_hi,
                             R_EIP == dyn86_trap_sentinel ? "yes" : "no");
                    wx86_vita_progress_c(t);
                }
            }
            dynablock_t* block = (skip || ACCESS_FLAG(F_TF))?NULL:DBGetBlock(emu, R_EIP, 1);
            // D2Vita residual TOCTOU (sequel to the DBGetBlock retry, see the
            // comment there): the lost-mark path (MarkDynablock: db->done=0,
            // under mutex_prot only) can still zero done BETWEEN DBGetBlock's
            // "valid block" break and the gate below. Upstream falls back to
            // the interpreter; here Run() is an aborting stub, and unlike the
            // hot block->block chain (LinkNext -> epilog -> re-lookup) this
            // re-entry path has no graceful fallback. Same transient-vs-
            // permanent argument as in DBGetBlock: re-lookup, bounded by the
            // same constant — exhaustion (or NULL: permanent FillBlock
            // failure, F_TF/skip single-step) still reaches the honest abort
            // below. No lock is held while spinning (DynaRun runs GIL-free;
            // DBGetBlock takes and releases its own).
            int dyn86_rerun = 0;
            while(block && !(block->done && block->block) && dyn86_rerun++<DYN86_DBGET_RETRY) {
                sched_yield();
                block = DBGetBlock(emu, R_EIP, 1);
            }
            if(!block || !block->block || !block->done) {
                /* D2Vita (lot eviction JIT) — SORTIE REPRENABLE, et pourquoi
                 * elle est indispensable a la periode de grace.
                 *
                 * Le recupereur ne rend la memoire d'un bloc que lorsque tous
                 * les autres fils invites sont sortis de DynaRun au moins une
                 * fois. Or, arene pleine, les fils qui ratent leur traduction
                 * tournent ICI, DANS DynaRun : ils bloquent sur mutex_dyndump
                 * dans LinkNext, echouent, recommencent. Ils ne franchissent
                 * ni prologue de bloc (donc le budget mis a zero ne les touche
                 * pas) ni trap. Resultat observe, mesure : 260 ajournements
                 * pour 2 recuperations, puis plus jamais rien — le progres
                 * demandait de la memoire, la memoire demandait le progres.
                 *
                 * On casse le cercle en faisant SORTIR le fil, exactement
                 * comme le fait deja le sillon de preemption de LinkNext :
                 * quit=1 sans erreur, EIP inchange. DynaRun rend la main,
                 * CpuBox86::run() voit un arret propre hors fenetre de trap,
                 * et run_guest reprend au meme EIP. Le fil a alors quitte
                 * DynaRun — sa generation avance, la grace passe, la vague est
                 * rendue, et sa traduction aboutit au tour suivant.
                 *
                 * BORNE, et sur QUOI elle porte. Sans borne ce serait un gel : si rien
                 * n'est jamais libere, tous les fils tourneraient indefiniment
                 * entre sortie et reprise, et un gel est PIRE qu'un plantage —
                 * il n'est ni attribuable ni rapporte.
                 * Mais compter les sorties de CE fil seul serait le mauvais
                 * critere : sous forte pression, un fil peut sortir et revenir
                 * des dizaines de fois pendant que le mecanisme rend
                 * effectivement de la memoire aux autres — il serait tue en
                 * plein succes collectif (mesure : morts=1 a 86 sorties alors
                 * que 1408 blocs venaient d'etre rendus). La borne porte donc
                 * sur l'ABSENCE DE PROGRES GLOBAL : le compteur ne monte que
                 * si dyn86_ev_reclaimed n'a pas bouge depuis la sortie
                 * precedente de ce fil. DYN86_OOM_EXITS sorties d'affilee sans
                 * qu'UN SEUL bloc ait ete rendu nulle part, c'est un vrai
                 * blocage, et le fil retombe alors sur la mort nommee. Le
                 * compteur est aussi remis a zero des qu'une traduction de ce
                 * fil aboutit (branche else, plus bas). */
                if((dyn86_jit_allocfail || dyn86_pool_near_full()) && dyn86_evict_armed()
                   && emu->dyn86_oomexit < DYN86_OOM_EXITS) {
                    if(dyn86_ev_reclaimed != emu->dyn86_oomwatch) {
                        emu->dyn86_oomwatch = dyn86_ev_reclaimed;
                        emu->dyn86_oomexit = 0;      /* ca avance : on patiente */
                    } else
                        ++emu->dyn86_oomexit;
                    ++dyn86_ev_oomexit;
                    /* Ceder AVANT de sortir, hors de tout verrou. Sans ca, ce
                     * fil ressort de run_guest et se rue immediatement sur
                     * mutex_dyndump ; les mutex pthread n'etant pas FIFO, il
                     * AFFAME les autres, dont celui que la grace attend. Vu en
                     * clair dans le journal : « retient=0(prof=1
                     * gen=13148/13148) » — l'emu principal, actif, bloque sur
                     * le verrou, generation figee, pendant 118 sorties du fil
                     * evinceur. La grace ne peut pas converger si le fil qui
                     * l'attend empeche les autres d'avancer. */
                    sched_yield();
                    emu->quit = 1;          /* EIP inchange : strictement reprenable */
                    continue;               /* while(!emu->quit) -> on sort */
                }
                /* LA mort. Run() est un talon sans interpreteur
                 * (shim/shim_impl.c), donc franchir cette ligne TUE le fil
                 * invite. Le compteur `dyn86_ev_fatal` reste reserve au cas
                 * allocateur (ci-dessous) pour ne pas fausser sa propre
                 * semantique historique, mais le DUMP, lui, est maintenant
                 * inconditionnel : distinguer "l'allocateur avait refuse" de
                 * "il n'a jamais refuse" EST la question, et elle ne se lit
                 * qu'ici, jamais sur le battement 10s qui arrive trop tard
                 * (voir vita_present.cpp, commentaire jitp=). */
                if(dyn86_jit_allocfail) {
                    ++dyn86_ev_fatal;
                    if(dyn86_ev_fatal==1) dyn86_ev_dump("MORT d'un fil invite — allocateur avait refuse");
                } else {
                    static int dyn86_ev_fatal_noalloc = 0;
                    if(!dyn86_ev_fatal_noalloc++) dyn86_ev_dump("MORT d'un fil invite — allocateur JAMAIS refuse");
                }
                skip = 0;
                // no block, of block doesn't have DynaRec content (yet, temp is not null)
                // Use interpreter (should use single instruction step...)
                dynarec_log(LOG_DEBUG, "%04d|Running Interpreter @%p, emu=%p\n", GetTID(), (void*)R_EIP, emu);
                if(box86_dynarec_test)
                    emu->test.clean = 0;
                {
    const uint32_t* sp = (R_ESP >= 0x1000 &&
                          R_ESP <= 0x7FFFFFEFu &&
                          getProtection(R_ESP) &&
                          getProtection(R_ESP + 28u))
                         ? (const uint32_t*)DYN86_G2H(R_ESP) : 0;
    uint32_t s0 = sp ? sp[0] : 0, s1 = sp ? sp[1] : 0, s2 = sp ? sp[2] : 0, s3 = sp ? sp[3] : 0;
    uint32_t s4 = sp ? sp[4] : 0, s5 = sp ? sp[5] : 0, s6 = sp ? sp[6] : 0, s7 = sp ? sp[7] : 0;
    uint8_t target_bytes[16] = {};
    if(R_EIP >= 0x1000u && R_EIP <= 0x7FFFFFEFu &&
       getProtection(R_EIP) && getProtection(R_EIP + 15u)) {
        memcpy(target_bytes, (const void*)DYN86_G2H(R_EIP), sizeof(target_bytes));
    }
    int trap_status = (dyn86_trap_lo && R_EIP >= dyn86_trap_lo &&
                       R_EIP < dyn86_trap_hi) ? 1 : 0;
    int sentinel_status = (dyn86_trap_sentinel && R_EIP == dyn86_trap_sentinel) ? 1 : 0;
    dynablock_t* source_block = block;
    char b[256];
    snprintf(b, sizeof b,
             "dyna: NOBLOCK/ABORT eip=0x%08x esp=0x%08x ebp=0x%08x esi=0x%08x edi=0x%08x eax=0x%08x [sp]=%08x,%08x,%08x,%08x blk=%p done=%d",
             (unsigned)R_EIP, (unsigned)R_ESP, (unsigned)R_EBP, (unsigned)R_ESI, (unsigned)R_EDI, (unsigned)R_EAX,
             s0, s1, s2, s3, (void*)block, block?block->done:-1);
    wx86_vita_progress_c(b);
    wx86_vita_progress_c(dyn86_noblock_reason(R_EIP));
    char n[320];
    snprintf(n, sizeof n,
             "[noblock snapshot] target=0x%08x source_block=%p esp0..7=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x "
             "eax=%08x ebx=%08x ecx=%08x edx=%08x esi=%08x edi=%08x ebp=%08x "
             "trap_window=%d sentinel=%d bytes=%02x%02x%02x%02x%02x%02x%02x%02x",
             (unsigned)R_EIP, (void*)source_block,
             s0,s1,s2,s3,s4,s5,s6,s7,
             (unsigned)R_EAX,(unsigned)R_EBX,(unsigned)R_ECX,(unsigned)R_EDX,
             (unsigned)R_ESI,(unsigned)R_EDI,(unsigned)R_EBP,
             trap_status,sentinel_status,
             target_bytes[0],target_bytes[1],target_bytes[2],target_bytes[3],
             target_bytes[4],target_bytes[5],target_bytes[6],target_bytes[7]);
    wx86_vita_progress_c(n);
    fprintf(stderr, "[noblock] %s\n", dyn86_noblock_reason(R_EIP));
    fflush(stderr);
    dyn86_dump_xfer();
}
            Run(emu, 1);
            } else {
                emu->dyn86_oomexit = 0;   /* une traduction a abouti : la borne repart de zero */
                dynarec_log(LOG_DEBUG, "%04d|Running DynaRec Block @%p (%p) of %d x86 insts (hash=0x%x) emu=%p\n", GetTID(), (void*)R_EIP, block->block, block->isize, block->hash, emu);
                // block is here, let's run it!
                /* D2Vita: this line is one per BLOCK ENTRY, and a guest loop
                 * re-enters the same block thousands of times per second, so on
                 * a stalled screen it buries everything else (an AVI status poll
                 * was invisible under 826 PROLOG lines in 77 s). With
                 * D2_PROLOG_THROTTLE=<ms> (WX86_ variant also accepted) an
                 * unchanged eip is logged at most once per window, and the lines
                 * folded into it are reported on the next one. A NEW eip is
                 * always logged, so no block ever disappears from the trace.
                 * Default 0 = off: the shipped trace is byte-for-byte unchanged. */
                { static int thr = -1, cap = -1;
                  if(thr < 0){ const char* e = getenv("WX86_PROLOG_THROTTLE");
                               if(!e) e = getenv("D2_PROLOG_THROTTLE");
                               thr = (e && *e) ? atoi(e) : 0;
                               if(thr < 0) thr = 0; }
                  /* D2_PROLOG=<n> (WX86_PROLOG also accepted): at most n PROLOG
                   * lines, and the default is 0 -- NO line at all. Each line is
                   * an fopen+fwrite+fclose on the memory card, and this site
                   * fires 47 times a second in every run so far (21,113 lines
                   * in 449 s), so the game's own loop rate could never be
                   * measured without the log in the way. The throttle below
                   * could not help: it folds repeats of ONE eip, and ~47
                   * different blocks cycle through the loop. */
                  if(cap < 0){ const char* e = getenv("WX86_PROLOG");
                               if(!e) e = getenv("D2_PROLOG");
                               cap = (e && *e) ? atoi(e) : 0;
                               if(cap < 0) cap = 0; }
                  static uint32_t last_eip = 0, folded = 0;
                  static uint64_t last_ms = 0, emitted = 0;
                  int dolog = ((uint64_t)cap > emitted) ? 1 : 0;
                  if(thr > 0){
                      struct timespec ts;
                      clock_gettime(CLOCK_MONOTONIC, &ts);
                      const uint64_t ms = (uint64_t)ts.tv_sec * 1000ull +
                                          (uint64_t)(ts.tv_nsec / 1000000l);
                      if(R_EIP == last_eip && last_ms && ms < last_ms + (uint64_t)thr){
                          ++folded; dolog = 0;
                      } else { last_eip = R_EIP; last_ms = ms; }
                  }
                  if(dolog){
                      char b[128];
                      if(folded)
                          snprintf(b, sizeof b, "dyna: PROLOG eip=0x%08x blk=%p code=%p (+%u)", (unsigned)R_EIP, (void*)block, block->block, (unsigned)folded);
                      else
                          snprintf(b, sizeof b, "dyna: PROLOG eip=0x%08x blk=%p code=%p", (unsigned)R_EIP, (void*)block, block->block);
                      folded = 0;
                      ++emitted;
                      wx86_vita_progress_c(b);
                  }
                }
            arm_prolog(emu, block->block);
            }
            if(emu->fork) {
                int forktype = emu->fork;
                emu->quit = 0;
                emu->fork = 0;
                emu = x86emu_fork(emu, forktype);
            }
            if(emu->quit && emu->uc_link) {
                emu->quit = 0;
                my_setcontext(emu, emu->uc_link);
            }
        }
#endif
        if(emu->flags.need_jmpbuf)
            emu->quit = 0;
    }
    // clear the setjmp
    emu->jmpbuf = old_jmpbuf;
    emu->xSPSave = old_savesp;
    /* MARQUE DE GRACE, sortie. La generation n'avance qu'en retombant a la
     * profondeur 0 : une activation imbriquee (DynaCall depuis un shim) ne
     * doit pas faire croire au recupereur que le fil est ressorti, il est
     * toujours dans le bloc exterieur. La generation est ecrite AVANT la
     * profondeur : un lecteur qui verrait la profondeur a 0 sans voir la
     * generation nouvelle conclurait quand meme « dehors », ce qui est vrai ;
     * l'ordre inverse permettrait de voir une generation neuve avec une
     * profondeur encore non nulle, ce qui est aussi vrai. Les deux lectures
     * sont sures, seul l'entrelacement a l'envers serait gratuit. */
    { volatile uint32_t* pd = &emu->dyn86_rundepth;
      volatile uint32_t* pg = &emu->dyn86_rungen;
      if (*pd == 1) *pg = *pg + 1;
      *pd = *pd - 1; }
    return 0;   // D2Vita: missing return in upstream Box86 (non-void function)
}