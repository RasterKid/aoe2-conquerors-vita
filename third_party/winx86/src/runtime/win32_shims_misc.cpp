// src/runtime/win32_shims_misc.cpp — see win32_shims_misc.h. DirectDraw/
// Bink/Smacker/ijl11 stubs: all constant "unavailable"/"not implemented"
// returns with zero state and zero dependency on any consumer-hosted
// helper. The surrounding catch-all group (remaining KERNEL32/USER32/GDI32/
// ADVAPI32/IMM32 entries, glide3x, VERSION/PSAPI module introspection)
// stays on the consumer side.
#include "win32_shims_misc.h"
#include "runtime/bridge.h"
#include "runtime/cpu.h"
#include <cstdarg>
#include <cstdio>
#include <functional>
#include <string>
#include <utility>
using namespace d2rt;

// Durable log line without pulling in a platform header: this unit also
// compiles in the engine's standalone harness, where the port's own include
// order would decide which vita_host.h wins. Same local-declaration pattern
// the dynarec (box86-dynarec/dynarec/dynablock.c) and mman_vita.c already use.
// Off console the engine defines it as a no-op, so the printf below is the
// only visible channel on a host run.
extern "C" void wx86_vita_progress_c(const char* msg);

namespace {
// One bounded line per DirectDraw call. Reached a handful of times at boot and
// never per frame, so it costs nothing — and it turns a silent 0x80004005 into
// a line that says which call site asked and with what arguments.
void dd_probe(const char* fmt, ...) {
    char m[256];
    va_list ap; va_start(ap, fmt); vsnprintf(m, sizeof m, fmt, ap); va_end(ap);
    wx86_vita_progress_c(m);
    static int n = 0;
    if (++n <= 8) std::printf("%s\n", m);       // host runs: the only channel
}

// Which module the RETURNING guest frame belongs to, as (base, rva). A shim has
// no guest frame of its own, so the return address sitting on the guest stack
// is exactly the call site a log needs. When it matches no loaded module the
// main executable is the fallback: Bridge keeps modules in load order and the
// consumer adds the EXE before every DLL.
uint32_t module_of_caller(Cpu& c, Bridge& br, uint32_t& rva) {
    const uint32_t ra = c.read_u32(c.reg(R_ESP));
    rva = ra;
    const std::vector<std::pair<uint32_t,uint32_t>> mods = br.loaded_modules();
    for (size_t i = 0; i < mods.size(); ++i) {
        if (ra >= mods[i].first && ra < mods[i].first + mods[i].second) {
            rva = ra - mods[i].first; return mods[i].first; } }
    return mods.empty() ? 0u : mods.front().first;
}
} // namespace

// (dd_probe / module_of_caller above; both used only by the DDRAW entries.)
void win32_shims_misc_install(Bridge& br){
    auto REG=[&](const char* dll,const char* name,uint32_t ac,std::function<uint32_t(Cpu&)> fn){
        Shim s; s.argc=ac; s.stdcall_cleanup=true; s.tag=std::string(dll)+"!"+name; s.fn=std::move(fn);
        br.register_shim(dll,name,s); };
    auto REGORD=[&](const char* dll,uint32_t ord,uint32_t ac,std::function<uint32_t(Cpu&)> fn){
        Shim s; s.argc=ac; s.stdcall_cleanup=true; s.tag=std::string(dll)+"!#"+std::to_string(ord); s.fn=std::move(fn);
        br.register_shim_ordinal(dll,ord,s); };

    // DirectDraw unavailable (DDERR_GENERIC) — same answer as a machine with no
    // DirectDraw driver installed. Still the default: the engine has no DDraw
    // object model yet (see the Phase-1 plan for the COM shim). What changed
    // here is only attribution: the refusal now names its caller, because a
    // bare 0x80004005 left no trace of whether the guest even asked for
    // DirectDraw before giving up on graphics.
    //
    // DirectDrawCreate(lpGUID, lplpDD, pUnkOuter) takes no window: hwnd is
    // reported as `non-parametre` on purpose rather than echoing a value this
    // runtime does not have at this point (the window arrives with
    // SetCooperativeLevel, Phase 1).
    REG("DDRAW.dll","DirectDrawCreate",3,[&br](Cpu&c)->uint32_t{
        const uint32_t guid=c.arg(0), ppDD=c.arg(1), outer=c.arg(2);
        uint32_t rva=0; const uint32_t base=module_of_caller(c,br,rva);
        dd_probe("ddraw: DirectDrawCreate guid=0x%08x(%s) ppDD=0x%08x outer=0x%08x "
                 "hwnd=non-parametre appelant=+0x%x (module 0x%08x) -> 0x80004005 DDERR_GENERIC",
                 guid, guid?"GUID fournie":"NULL (peripherique par defaut)", ppDD, outer,
                 rva, base);
        return 0x80004005u; });
    // The callback is deliberately never invoked (0 enumeration), and the line
    // says so: a guest that reacts to "no devices" differently from "no
    // callback" must not be left guessing.
    REG("DDRAW.dll","DirectDrawEnumerateA",2,[&br](Cpu&c)->uint32_t{
        const uint32_t cb=c.arg(0), ctx=c.arg(1);
        uint32_t rva=0; const uint32_t base=module_of_caller(c,br,rva);
        dd_probe("ddraw: DirectDrawEnumerateA callback=0x%08x ctx=0x%08x "
                 "appelant=+0x%x (module 0x%08x) -> DD_OK, 0 peripherique, callback JAMAIS invoque",
                 cb, ctx, rva, base);
        return 0u; });

    // Bink/Smacker: NULL "player unavailable" — a caller that handles a
    // missing codec gracefully skips the video cleanly.
    REG("binkw32.dll","_BinkOpen@8",2,[](Cpu&){ return 0u; });
    REG("binkw32.dll","_BinkClose@4",1,[](Cpu&){ return 0u; });
    REG("binkw32.dll","_BinkDoFrame@4",1,[](Cpu&){ return 0u; });
    REG("binkw32.dll","_BinkNextFrame@4",1,[](Cpu&){ return 0u; });
    REG("binkw32.dll","_BinkWait@4",1,[](Cpu&){ return 0u; });
    REG("binkw32.dll","_BinkCopyToBuffer@28",7,[](Cpu&){ return 0u; });
    REG("binkw32.dll","_BinkDDSurfaceType@4",1,[](Cpu&){ return 0u; });
    REG("binkw32.dll","_BinkSetSoundSystem@8",2,[](Cpu&){ return 1u; });
    REG("binkw32.dll","_BinkOpenDirectSound@4",1,[](Cpu&){ return 0u; });
    REG("smackw32.dll","_SmackOpen@12",3,[](Cpu&){ return 0u; });
    REG("smackw32.dll","_SmackClose@4",1,[](Cpu&){ return 0u; });
    REG("smackw32.dll","_SmackDoFrame@4",1,[](Cpu&){ return 0u; });
    REG("smackw32.dll","_SmackNextFrame@4",1,[](Cpu&){ return 0u; });
    REG("smackw32.dll","_SmackWait@4",1,[](Cpu&){ return 0u; });
    REG("smackw32.dll","_SmackToBuffer@28",7,[](Cpu&){ return 0u; });

    // ijl11 (Intel JPEG, by ordinal): clean error path.
    REGORD("ijl11.dll",2,1,[](Cpu&){ return 0xFFFFFFFEu; });                      // ijlFree   -> clean error
    REGORD("ijl11.dll",3,1,[](Cpu&){ return 0xFFFFFFFEu; });                      // ijlRead
    REGORD("ijl11.dll",5,1,[](Cpu&){ return 0xFFFFFFFEu; });                      // ijlInit? (failure -> error path)

    // IMM32: no IME present, consistent responses.
    REG("IMM32.dll","ImmGetContext",1,[](Cpu&){ return 0u; });
    REG("IMM32.dll","ImmReleaseContext",2,[](Cpu&){ return 1u; });
    REG("IMM32.dll","ImmIsIME",1,[](Cpu&){ return 0u; });
    REG("IMM32.dll","ImmGetOpenStatus",1,[](Cpu&){ return 0u; });
    REG("IMM32.dll","ImmSetOpenStatus",2,[](Cpu&){ return 1u; });
    REG("IMM32.dll","ImmGetConversionStatus",3,[](Cpu&c){ if(c.arg(1)) c.write_u32(c.arg(1),0); if(c.arg(2)) c.write_u32(c.arg(2),0); return 1u; });
    REG("IMM32.dll","ImmSetConversionStatus",3,[](Cpu&){ return 1u; });
    REG("IMM32.dll","ImmGetCandidateListA",4,[](Cpu&){ return 0u; });
    REG("IMM32.dll","ImmGetCandidateListCountA",2,[](Cpu&c){ if(c.arg(1)) c.write_u32(c.arg(1),0); return 0u; });
    REG("IMM32.dll","ImmGetCompositionStringA",4,[](Cpu&){ return 0u; });
    REG("IMM32.dll","ImmSimulateHotKey",2,[](Cpu&){ return 1u; });
}
