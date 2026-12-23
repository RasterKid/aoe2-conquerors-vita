// ddraw_emul.h — COM/vtable-based DirectDraw guest emulation (Phase 1).
//
// Same shape as ds_emul.h, for the same reason: a 1997 Win32 game imports only
// DirectDrawCreate / DirectDrawEnumerateA and reaches everything else through
// COM vtables. Bridge::shim_trap returns a guest VA per shim, and a table of
// such VAs IS a vtable; x86 COM methods are stdcall with `this` pushed first,
// so Shim{argc = 1 + nparams, stdcall_cleanup = true} with cpu.arg(0) == this
// covers the calling convention — no Bridge change, no hand-written assembly.
//
// The engine owns the object model; the host supplies only what depends on the
// machine it runs on: where guest-visible pixel memory comes from, how a frame
// reaches the screen, and what happens at a frame boundary.
//
// Scope (deliberate, Phase 1): 8bpp primary + back buffers, Lock/Unlock,
// Flip, Blt/BltFast, palettes, mode/caps queries, and a clipper object that
// records SetHWnd but keeps no clip list (every surface is full-screen here).
// Overlays, 3D, clip lists, GetDC and 16bpp are NOT implemented; every unimplemented
// slot logs itself once and returns E_NOTIMPL, never DD_OK — a guest that asks
// for something we pretend to support fails later and elsewhere.
#pragma once
#include <cstdint>
#include <functional>

namespace d2rt { class Bridge; class Cpu; }

namespace d2rt { namespace ddraw {

// What the embedding host provides. All fields are optional in the sense that
// install() reports which are missing rather than crashing: a host without a
// presenter still gets a working object model (the guest draws, nothing shows).
struct HostOps {
    // Guest-address arena for surface pixels. These MUST be ordinary guest
    // memory (not scratch): the guest locks them and writes them directly, and
    // the host reads the same bytes when presenting.
    uint32_t (*va_alloc)(uint32_t n) = nullptr;
    // Show one surface. `pal_bgra` is 256 entries of B,G,R,0 (the DIB order the
    // presenter already takes) or null for non-palettized surfaces.
    void (*present)(const uint8_t* px, int w, int h, int bpp,
                    const uint8_t* pal_bgra) = nullptr;
    // Called once per Flip, after presenting: frame pacing, audio pump,
    // watchdog liveness. The engine does not know what a "frame" costs on the
    // host, so it never calls this itself.
    std::function<void(Cpu&)> on_frame;
    // Durable log sink (on Vita printf reaches nobody).
    std::function<void(const char*)> log;
    // Guest clock in ms, for the Flip-rate line.
    uint32_t (*tick_ms)(Cpu& c) = nullptr;
};

// Registers DirectDrawCreate/DirectDrawEnumerateA plus the 24+36+7+9 COM
// method slots and allocates their trap slots unconditionally (alloc_trap advances a
// fixed 16 bytes per slot, so gating allocation on the knob would shift guest
// memory layout between the enabled and disabled paths — see bridge.h's
// shim_trap_existing note). Call once, before Bridge::link(), after
// win32_shims_misc_install() so this entry point wins the DDRAW.dll key.
void install(Bridge& br, Cpu& cpu, const HostOps& ops);

// D2_DDRAW / WX86_DDRAW: default armed. Disarmed, DirectDrawCreate returns
// DDERR_GENERIC — the pre-shim behaviour.
bool enabled();

}} // namespace d2rt::ddraw
