// win32_shims_aoe.h -- Win32 imports that Age of Empires (EMPIRES2.EXE) needs
// and that nothing else in the port registers: the IME context trio, the GDI
// font/palette/region remainder, a KERNEL32 crt/file-mapping remainder,
// USER32 timers/capture/update-region, the whole WINMM MCI/mixer/mmio family,
// the three DPLAYX ordinals it imports, and MSVFW32's MCI window plus the
// ICInfo codec probe that gates movie playback.
//
// These are the honest "not available on this platform" answers, not D2
// behavior: no IME, no CD audio, no MCI video window, no DirectPlay. Each is
// registered with its REAL stdcall argument count, because a wrong argc shifts
// the guest stack on every call (the very failure mode the default shim's
// controlled stop exists to avoid).
#pragma once
namespace d2rt { class Bridge; }

void win32_shims_aoe_install(d2rt::Bridge& br);
