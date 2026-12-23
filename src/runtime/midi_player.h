// src/runtime/midi_player.h -- the sequencer behind WINMM's MCI calls.
//
// Age of Empires (Ghidra: FUN_0041f900, the MCI branch at case 2) builds
// "<root>music<NN>.mid", checks the file with _open(), then calls
//   mciSendCommandA(0, MCI_OPEN 0x803, MCI_OPEN_TYPE|MCI_OPEN_TYPE_ID|
//                   MCI_OPEN_ELEMENT (0x3200), &parms)
// with parms.lpstrDeviceType = 0x20b (a STRING RESOURCE ID, not a pointer)
// and parms.lpstrElementName = the file. It then sends MCI_SEEK (0x807) and
// MCI_PLAY (0x806).
//
// This module answers those calls with a real Standard MIDI File player and a
// small synthesiser that mixes into the guest's own DirectSound mixer, so the
// music shares the one BGM port the port already owns.
//
// Age of Empires II uses MP3 files instead (Sound/stream/*.MP3 and the
// scenario/campaign briefings): open() also accepts a .mp3 element name and
// decodes it with minimp3 into the same mixer, with the same MCI controls.
#pragma once
#include <cstdint>

namespace d2rt { namespace midi {

// 0 on success, else an MCI error code (275 = file not found).
uint32_t open(const char* guest_element);   // guest path, e.g. "sound\music1.mid"
void     close();
void     play(uint32_t from_ms);
void     stop();
void     pause(bool on);
bool     loaded();
bool     playing();
// Answered to the guest's MCI_STATUS (0x814): where the sequence is, and how
// long it is, both in ms. The game polls the status, so a track that never
// reports "stopped" is a track the game never replaces.
uint32_t position_ms();
uint32_t length_ms();
// Monotonic count of tracks that reached their natural end. The MCI shim
// turns each new end into MM_MCINOTIFY for a track started with MCI_NOTIFY.
uint32_t end_count();

// Add this module's audio into the mixer's stereo accumulation buffer.
// `rate` is the mixer's rate (ds_emul kRate). Safe to call every grain.
void     mix(int32_t* acc, int frames, int rate);

}}
