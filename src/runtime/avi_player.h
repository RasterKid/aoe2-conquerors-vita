// src/runtime/avi_player.h -- the AVI video path behind MSVFW32!MCIWndCreateA.
//
// Age of Empires plays its logos/intros through MCIWnd: it asks MSVFW32 for an
// MCI window bound to an .avi file, hooks that window's proc, and sends
// MCIWNDM_PLAYFROM. This runtime has no MCI and no window manager, but the
// files themselves are plain AVI 1.0 with Indeo 3.2 video and (in this
// install) no audio stream at all, so the whole path is replayable without
// MSVFW32: this module parses the container, decodes with indeo3.cpp, and
// presents through the same d2vita_present() the GDI path uses.
//
// It deliberately touches NO DirectDraw surface, NO palette and NO audio
// sink: the frame is presented as a 32bpp image, so a video can never
// corrupt the game's 8bpp surfaces or its mixer state.
//
// The window handle handed to the guest is a real (zeroed) guest pointer in
// the runtime's scratch arena, so a guest that dereferences its HWND reads
// zeros instead of faulting. Messages addressed to it are intercepted in the
// USER32 shims -- see avi_is_mci_window().
#pragma once
#include <cstdint>

#include "runtime/cpu.h"   // Cpu: 0x46a writes its answer into guest memory

namespace d2rt {

// MCIWndCreateA(parent, hinst, style, file). Returns the pseudo HWND, or 0
// when the file cannot be resolved/parsed (the guest then takes its own "no
// video" path, exactly as it did before this module existed).
uint32_t avi_create(const char* guest_path);

// True when `hwnd` is the pseudo MCI window (SendMessageA/SetWindowLongA/
// GetWindowLongA must not treat it as a real window).
bool avi_is_mci_window(uint32_t hwnd);
uint32_t avi_mci_hwnd();

// MCIWnd window proc installed by the guest (SetWindowLongA(hwnd, -4, proc)).
void     avi_set_notify_proc(uint32_t proc);
uint32_t avi_notify_proc();

// SendMessageA to the pseudo MCI window: MCIWNDM_PLAYFROM starts playback,
// 0x46a answers with the MCI status MODE string in `lp` (see the case).
uint32_t avi_message(Cpu& c, uint32_t msg, uint32_t wp, uint32_t lp);

// Pump, called from the guest's message loop (PeekMessageA). Decodes and
// presents whatever is due. Returns true ONCE, when playback has just
// finished -- the caller must then deliver MM_MCINOTIFY to the notify proc,
// because the guest blocks waiting for it.
bool avi_tick();

void avi_stop();

uint32_t avi_length_ms();
uint32_t avi_position_ms();
bool     avi_playing();

} // namespace d2rt
