// src/platform/cracktro_music.h -- built-in Amiga-style arpeggio track for the
// pre-game cracktro. Self-contained software synth (no tracker file needed):
// 4 ProTracker-style channels driven at 125 BPM / speed 6, 8-bar loop.
// Implemented on Vita in cracktro_music.cpp; no-op stubs on other builds.
#ifndef D2VITA_CRACKTRO_MUSIC_H
#define D2VITA_CRACKTRO_MUSIC_H

#ifdef __cplusplus
extern "C" {
#endif

// Opens the BGM audio port and starts the music thread. Returns 1 on success,
// 0 on failure (the intro then runs silently).
int rasterkid_music_start(void);

// Stops the music thread, drains and releases the BGM audio port.
void rasterkid_music_stop(void);

#ifdef __cplusplus
}
#endif

#endif // D2VITA_CRACKTRO_MUSIC_H
