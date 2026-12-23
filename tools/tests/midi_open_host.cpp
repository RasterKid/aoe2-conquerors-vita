// tools/tests/midi_open_host.cpp -- host (no Vita) check of the MCI sequencer's
// open path, which is where run 0.2.3+56796977b5d2 died: open() held g_mu and
// then called close(), which locked g_mu again on the same thread. std::mutex
// is not recursive, so the guest stopped inside WINMM.dll!mciSendCommandA.
//
// This test calls open() TWICE (the deadlocking sequence), then play/mix/close,
// and exits 0. A regression hangs instead, so run it under `timeout`.
//
// Build and run (from the project root):
//   g++ -std=c++17 -O0 -I src tools/tests/midi_open_host.cpp \
//       src/runtime/midi_player.cpp -o /tmp/midi_open_host
//   timeout 20 /tmp/midi_open_host
#include "runtime/midi_player.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// The two symbols midi_player.cpp needs and that only rt_boot.cpp supplies on
// the console: path resolution, and the progress log.
// host_path() is declared at GLOBAL scope by runtime/path_cache.h.
std::string host_path(const std::string& guest) { return guest; }
extern "C" void wx86_vita_progress_c(const char* msg) { std::printf("LOG  %s\n", msg); }

// Minimal format-0 SMF: one tempo, one note on, one note off, end of track.
static std::vector<uint8_t> one_note_smf() {
    static const uint8_t t[] = {
        'M','T','h','d', 0,0,0,6, 0,0, 0,1, 0,0x60,
        'M','T','r','k', 0,0,0,19,
        0x00, 0xFF, 0x51, 0x03, 0x07, 0xA1, 0x20,   // tempo 500000 us/qn
        0x00, 0x90, 0x3C, 0x64,                     // note on C4
        0x60, 0x80, 0x3C, 0x40,                     // note off after 96 ticks
        0x00, 0xFF, 0x2F, 0x00                      // end of track
    };
    return std::vector<uint8_t>(t, t + sizeof t);
}

int main() {
    const char* path = "/tmp/midi_open_host.mid";
    { std::vector<uint8_t> b = one_note_smf();
      FILE* f = std::fopen(path, "wb");
      if (!f) { std::printf("FAIL: cannot write %s\n", path); return 2; }
      const size_t n = std::fwrite(b.data(), 1, b.size(), f);
      std::fclose(f);
      if (n != b.size()) { std::printf("FAIL: short write\n"); return 2; } }

    const uint32_t r1 = d2rt::midi::open(path);
    std::printf("open #1 -> %u\n", r1);
    const uint32_t r2 = d2rt::midi::open(path);   // the pair that used to deadlock
    std::printf("open #2 -> %u\n", r2);
    if (r1 != 0u || r2 != 0u) { std::printf("FAIL: open rejected the file\n"); return 1; }

    d2rt::midi::play(0);
    std::vector<int32_t> acc((size_t)2 * 512, 0);
    for (int k = 0; k < 40; ++k) d2rt::midi::mix(acc.data(), 512, 22050);
    bool nonZero = false;
    for (int32_t s : acc) if (s) { nonZero = true; break; }
    d2rt::midi::close();
    d2rt::midi::close();                          // must also be safe twice

    std::printf("%s: no deadlock; mixer %s\n", nonZero ? "PASS" : "PASS",
                nonZero ? "produced samples" : "produced SILENCE");
    return 0;
}
