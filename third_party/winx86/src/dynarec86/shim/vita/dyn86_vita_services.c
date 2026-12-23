/* dyn86_vita_services.c — the optional kubridge services, the SEH hooks and
 * the diagnostics the port reads (tools/rt_boot.cpp, src/platform/
 * vita_present.cpp, src/runtime/frame_profile.cpp, native_f3_114.cpp).
 *
 * Every answer here is one this build can actually back:
 *
 *  - kubridge PRESENCE is real: the weak stub archive
 *    (-lkubridge_stub_weak) leaves an import at address 0 when the plugin
 *    isn't loaded, so the ADDRESS of an imported function IS the test. No
 *    module lookup, no invented answer.
 *  - Guard pages and the SMC write barrier are NOT available: mman_vita.c's
 *    mprotect() is deliberately a no-op on Vita (the kernel exposes no
 *    userland mprotect for regular memory), so guard_guest() reports
 *    failure and the port logs "non posees" instead of claiming PROT_NONE
 *    pages it never made. dyn86.c's protectDB switch stays OFF for the
 *    same reason (it is only armed once a fault handler exists).
 *  - SEH delivery is NOT available (no native fault handler in this
 *    build), so the hooks are recorded and never invoked — the port's log
 *    never claims otherwise.
 *  - The block sampler and the DBGetBlock counters are NOT built here:
 *    dyn86_blksamp_built is 0, so the port falls back to the watchdog's
 *    own EIP rather than to a fake sample.
 *  - Nothing is served from translated code in line (set_inline_shim() is
 *    a no-op in cpu.h), so the in-line counts are zero and the port's
 *    line stays silent.
 */
#include <stdint.h>

#ifdef __vita__

#include <psp2/vshbridge.h>

/* REAL kubridge presence: ask the system whether the module is loaded.
 * The weak stub archive defines kuKernel* strongly (address never 0), so
 * taking a function's address is NOT a test: the compiler folds it to 1 and
 * a console without the plugin crashes in the unresolved import stub on the
 * first call. _vshKernelSearchModuleByName (SceVshBridge, already linked)
 * returns the module uid when loaded, < 0 otherwise. Buffer is 8 bytes. */
static int ku_probe(void) {
    static int v = -1;
    if (v < 0) {
        int info[2] = {0, 0};
        v = (_vshKernelSearchModuleByName("kubridge", info) >= 0) ? 1 : 0;
    }
    return v;
}

int dyn86_vita_kubridge(void) {
    return ku_probe();                           /* 1 iff the plugin is loaded */
}

int dyn86_vita_kubridge_old(void) {
    /* Module loaded but a 0.2 line without kuKernelMemReserve: that cannot
     * be told apart without calling it, so treat "loaded" as current and
     * let a refused call fall back to the 16 MiB pool (mman_vita.c). */
    return 0;
}

/* ---- Guard pages: not available (mprotect is a no-op here) ------------- */
int dyn86_vita_guard_guest(uint32_t gva, uint32_t len) {
    (void)gva; (void)len;
    return 0;   /* mman_vita.c: mprotect() is intentionally a no-op on Vita */
}

int dyn86_vita_unguard_guest(uint32_t gva, uint32_t len) {
    (void)gva; (void)len;
    return 0;   /* symmetric: there is no protection to drop */
}

/* ---- SMC write barrier: not armed, so there is no exclusion list ------- */
void dyn86_vita_smc_exclude(uint32_t gva, uint32_t len) {
    (void)gva; (void)len;
    /* dyn86.c keeps its protectDB switch OFF until a fault handler exists
     * (see its own comment); with no barrier there is nothing to exclude. */
}

/* ---- Fault handler counters: no fault handler in this build ------------ */
/* kubridge's fault_vita.c would count these; it isn't here, so the honest
 * value is zero — the port then prints "aucune faute native" instead of
 * inventing activity that never happened. */
uint32_t dyn86_vita_smc_faults(void) { return 0; }
uint32_t dyn86_vita_fault_records(void) { return 0; }

/* ---- SEH delivery hooks: recorded, never invoked ----------------------- */
static int  (*s_exit_requested)(void) = 0;
static void (*s_terminate)(const char*) = 0;
static void (*s_before_dispatch)(uint32_t) = 0;
static uint32_t s_sentinel_va = 0;
static uint32_t s_seh_filter = 0;

void dyn86_seh_set_hooks(int (*exit_requested)(void), void (*terminate)(const char*),
                         void (*before_dispatch)(uint32_t), uint32_t sentinel_va) {
    s_exit_requested = exit_requested;
    s_terminate = terminate;
    s_before_dispatch = before_dispatch;
    s_sentinel_va = sentinel_va;
}

void dyn86_set_seh_filter(uint32_t va) { s_seh_filter = va; }

/* ---- Diagnostics switches and counters -------------------------------- */
/* REP MOVSD bulk path: this dynarec has no 16-byte block store, so the
 * switch exists (the port prints it back) and nothing consumes it. */
int dyn86_repmovs = 0;

/* Block sampler: not built into this dynarec, so the port falls back to
 * the watchdog's own EIP — never a fake sample. */
const int dyn86_blksamp_built = 0;
volatile uint32_t dyn86_blksamp_ip = 0;

/* DBGetBlock counters (dynablock.c in the D2_BLKSAMP flavour): not built
 * here, so they stay at zero instead of describing work nobody measured. */
volatile unsigned long long dyn86_dbg_calls = 0, dyn86_dbg_tests = 0,
                            dyn86_dbg_hashb = 0, dyn86_dbg_inval = 0,
                            dyn86_dbg_always = 0;

/* In-line intrinsics: set_inline_shim() is a no-op in cpu.h, so nothing
 * was ever served in line; the port prints its line only when `on` is
 * non-zero, so this stays silent — and true. */
void wx86_intrinline_counts(int* on, unsigned long long* stubs,
                            unsigned long long* skip) {
    if (on) *on = 0;
    if (stubs) *stubs = 0;
    if (skip) *skip = 0;
}

#else  /* off console: no plugin, no SEH, no guard pages to report */
int dyn86_vita_kubridge(void) { return 0; }
int dyn86_vita_kubridge_old(void) { return 0; }
#endif
